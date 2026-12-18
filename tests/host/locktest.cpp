// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the kernel's locks (built for Android, run on the device): shm::Lock,
// mutual exclusion across processes and recovery of a lock whose owner was killed while
// holding it, and fcntl's advisory locks, whose owner a query reports as a guest pid.
//   scripts/test-host.sh
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <sys/mman.h>

#include "../../kernel/bsd_lock.h"
#include "../../kernel/commpage.h"
#include "../../kernel/darwin.h"
#include "../../kernel/lock.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

static std::atomic<int> g_recoveries{0};

namespace idroid {
void logf(const char* fmt, ...) {
  if (fmt && strstr(fmt, "recovered a lock")) g_recoveries.fetch_add(1, std::memory_order_relaxed);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

using namespace idroid;

struct Shared {
  shm::Lock lock;
  uint64_t counter;
  std::atomic<uint32_t> held;
};

static double now() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

// Darwin's struct flock, as a guest passes it: the ABI the kernel converts.
struct DFlock {
  int64_t start, len;
  int32_t pid;
  int16_t type, whence;
};
enum : int16_t { kRead = 1, kUnlock = 2, kWrite = 3 };
enum : int { kGetlk = 7, kSetlk = 8, kSetlkwTimeout = 10,
             kOfdSetlk = 90, kOfdGetlk = 92, kOfdSetlkwTimeout = 93 };

static DFlock* g_lock_buf;  // a page in the guest's address range

// Runs one of fcntl's lock commands on a Darwin struct flock in guest memory.
static trap::Sys guest_lock(int fd, int cmd, DFlock& df) {
  memcpy(g_lock_buf, &df, sizeof df);
  trap::Sys r = trap::do_fcntl_lock(fd, cmd, reinterpret_cast<uint64_t>(g_lock_buf));
  memcpy(&df, g_lock_buf, sizeof df);
  return r;
}

// A different open description holds an OFD write lock throughout this wait.
// Darwin's flocktimeout appends a timespec to the flock written by guest_lock.
static void check_timeout(int fd, int cmd, int& failures) {
  const timespec timeout{0, 750000};
  memcpy(g_lock_buf + 1, &timeout, sizeof timeout);
  DFlock df{120, 1, 0, kWrite, SEEK_SET};
  const double start = now();
  const auto r = guest_lock(fd, cmd, df);
  const double elapsed = now() - start;
  // Scheduling can lengthen a wait, but it must not expire early.
  const bool ok = r.err == darwin::ETIMEDOUT_ && elapsed >= timeout.tv_nsec / 1e9;
  printf("timed lock %d: %s (err %d, %.1f us)\n", cmd, ok ? "ok" : "FAILED", r.err, elapsed * 1e6);
  if (!ok) failures++;
}

// What a query found: type, owner pid and range. A query that finds nothing reports
// only F_UNLCK; the other fields are not defined then.
struct Found {
  int16_t type;
  int32_t pid;
  int64_t start, len;
};

// Asks a query in a child process - another guest process - and checks its answer.
// `path` opens the child its own descriptor (its own open file description), for an
// OFD lock, which a query from the holder's own description does not see.
static void check_query(const char* what, const char* path, int fd, int cmd, DFlock df,
                        Found want, int& failures) {
  fflush(stdout);  // a child's flush must not print the parent's buffered lines again
  pid_t c = fork();
  if (c == 0) {
    int qfd = path ? open(path, O_RDWR) : fd;
    trap::Sys r = guest_lock(qfd, cmd, df);
    bool ok = r.err == 0 && df.type == want.type;
    if (want.type != kUnlock)
      ok = ok && df.pid == want.pid && df.start == want.start && df.len == want.len;
    printf("%s: %s (err %d, type %d, pid %d, %lld+%lld)\n", what, ok ? "ok" : "FAILED", r.err,
           df.type, df.pid, (long long)df.start, (long long)df.len);
    fflush(stdout);
    _exit(ok ? 0 : 1);
  }
  int st = 0;
  waitpid(c, &st, 0);
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) failures++;
}

static std::atomic<int> g_lock_sigusr1_seen{0};
static_assert(std::atomic<int>::is_always_lock_free);

static void on_lock_sigusr1(int) {
  g_lock_sigusr1_seen.fetch_add(1, std::memory_order_release);
}

static bool thread_is_sleeping(int tid) {
  char path[64];
  snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
  int fd = open(path, O_RDONLY);
  if (fd < 0) return false;
  char buf[512];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return false;
  buf[n] = '\0';
  const char* rparen = strrchr(buf, ')');
  return rparen && rparen[1] == ' ' && rparen[2] == 'S';
}

static bool wait_thread_sleeping(int tid, double timeout_s) {
  const double deadline = now() + timeout_s;
  while (now() < deadline) {
    if (thread_is_sleeping(tid)) return true;
    struct timespec ts{0, 200 * 1000};
    nanosleep(&ts, nullptr);
  }
  return false;
}

static int wait_atomic_nonzero(const std::atomic<int>& v, double timeout_s) {
  const double deadline = now() + timeout_s;
  for (;;) {
    int cur = v.load(std::memory_order_acquire);
    if (cur != 0) return cur;
    if (now() >= deadline) return 0;
    struct timespec ts{0, 100 * 1000};
    nanosleep(&ts, nullptr);
  }
}

struct LockErrnoState {
  idroid::Lock lock;
  std::atomic<int> w1_tid{0};
  std::atomic<int> w1_acquired{0};
  std::atomic<int> w1_release_go{0};
  std::atomic<int> w2_tid{0};
  int w1_errno_after_lock = 0;
  int w1_errno_after_unlock = 0;
  int w2_errno_after_lock = 0;
  int w2_errno_after_unlock = 0;
};

static constexpr int kErrnoUncontendedLock = ENOENT;
static constexpr int kErrnoUncontendedHold = EAGAIN;
static constexpr int kErrnoMainUnlock = EPIPE;
static constexpr int kErrnoW1Acquire = ENOENT;
static constexpr int kErrnoW1Unlock = EACCES;
static constexpr int kErrnoW2 = ESRCH;

static void* lock_errno_worker1(void* arg) {
  auto* st = static_cast<LockErrnoState*>(arg);
  const int tid = static_cast<int>(gettid());
  errno = kErrnoW1Acquire;
  st->w1_tid.store(tid, std::memory_order_release);
  st->lock.lock();
  st->w1_errno_after_lock = errno;
  st->w1_acquired.store(1, std::memory_order_release);
  while (st->w1_release_go.load(std::memory_order_acquire) == 0) {
    futex_call(&st->w1_release_go, FUTEX_WAIT_PRIVATE, 0);
  }
  errno = kErrnoW1Unlock;
  st->lock.unlock();
  st->w1_errno_after_unlock = errno;
  return nullptr;
}

static void* lock_errno_worker2(void* arg) {
  auto* st = static_cast<LockErrnoState*>(arg);
  const int tid = static_cast<int>(gettid());
  errno = kErrnoW2;
  st->w2_tid.store(tid, std::memory_order_release);
  st->lock.lock();
  st->w2_errno_after_lock = errno;
  st->lock.unlock();
  st->w2_errno_after_unlock = errno;
  return nullptr;
}

static void test_kernel_lock_errno(int& failures) {
  bool ok = true;

  // Uncontended lock/unlock and Hold must not disturb errno.
  {
    idroid::Lock lock;
    errno = kErrnoUncontendedLock;
    lock.lock();
    if (errno != kErrnoUncontendedLock) ok = false;
    lock.unlock();
    if (errno != kErrnoUncontendedLock) ok = false;

    errno = kErrnoUncontendedHold;
    {
      idroid::Hold h(lock);
      if (errno != kErrnoUncontendedHold) ok = false;
    }
    if (errno != kErrnoUncontendedHold) ok = false;
  }

  // Install SIGUSR1 without SA_RESTART so FUTEX_WAIT_PRIVATE returns EINTR internally.
  g_lock_sigusr1_seen.store(0, std::memory_order_relaxed);
  struct sigaction sa {};
  struct sigaction old_sa {};
  sa.sa_handler = on_lock_sigusr1;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigset_t sigusr1_set;
  sigset_t old_mask;
  sigemptyset(&sigusr1_set);
  sigaddset(&sigusr1_set, SIGUSR1);
  const bool mask_changed = pthread_sigmask(SIG_UNBLOCK, &sigusr1_set, &old_mask) == 0;
  const bool sa_installed = sigaction(SIGUSR1, &sa, &old_sa) == 0;
  if (!mask_changed || !sa_installed) ok = false;

  LockErrnoState st;
  st.lock.lock();

  pthread_t th1{};
  pthread_t th2{};
  bool th1_started = false;
  bool th2_started = false;

  if (ok) {
    th1_started = pthread_create(&th1, nullptr, lock_errno_worker1, &st) == 0;
    if (!th1_started) ok = false;
  }

  if (th1_started) {
    const int tid1 = wait_atomic_nonzero(st.w1_tid, 2.0);
    if (tid1 == 0 || !wait_thread_sleeping(tid1, 2.0)) {
      ok = false;
    } else if (pthread_kill(th1, SIGUSR1) != 0) {
      ok = false;
    } else if (wait_atomic_nonzero(g_lock_sigusr1_seen, 2.0) == 0) {
      ok = false;
    } else if (!wait_thread_sleeping(tid1, 2.0)) {
      ok = false;
    } else if (st.w1_acquired.load(std::memory_order_acquire) != 0) {
      ok = false;
    }
  }

  // Release the lock while preserving main's sentinel errno across the contended wake.
  errno = kErrnoMainUnlock;
  st.lock.unlock();
  const int main_errno_after_unlock = errno;
  if (main_errno_after_unlock != kErrnoMainUnlock) ok = false;

  if (th1_started) {
    if (wait_atomic_nonzero(st.w1_acquired, 2.0) == 0) {
      ok = false;
    } else {
      // Queue a second contender before worker 1 unlocks so worker 1 also exercises
      // contended FUTEX_WAKE_PRIVATE while holding its sentinel errno.
      th2_started = pthread_create(&th2, nullptr, lock_errno_worker2, &st) == 0;
      if (!th2_started) {
        ok = false;
      } else {
        const int tid2 = wait_atomic_nonzero(st.w2_tid, 2.0);
        if (tid2 == 0 || !wait_thread_sleeping(tid2, 2.0)) ok = false;
      }
    }
    st.w1_release_go.store(1, std::memory_order_release);
    futex_call(&st.w1_release_go, FUTEX_WAKE_PRIVATE, 1);
    pthread_join(th1, nullptr);
  }
  if (th2_started) pthread_join(th2, nullptr);

  if (sa_installed) sigaction(SIGUSR1, &old_sa, nullptr);
  if (mask_changed) pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);

  if (th1_started) {
    if (st.w1_errno_after_lock != kErrnoW1Acquire || st.w1_errno_after_unlock != kErrnoW1Unlock) {
      ok = false;
    }
  }
  if (th2_started) {
    if (st.w2_errno_after_lock != kErrnoW2 || st.w2_errno_after_unlock != kErrnoW2) {
      ok = false;
    }
  }

  // Verify the lock remains usable after contended/interrupted acquisition and release.
  {
    errno = kErrnoUncontendedLock;
    idroid::Hold h(st.lock);
    if (errno != kErrnoUncontendedLock) ok = false;
  }
  if (errno != kErrnoUncontendedLock) ok = false;

  printf("kernel lock errno: %s (sigusr1=%d, main=%d, w1=%d/%d, w2=%d/%d)\n", ok ? "ok" : "FAILED",
         g_lock_sigusr1_seen.load(std::memory_order_relaxed), main_errno_after_unlock,
         st.w1_errno_after_lock, st.w1_errno_after_unlock, st.w2_errno_after_lock,
         st.w2_errno_after_unlock);
  if (!ok) failures++;
}

int main() {
  shm::init();
  Shared* s = shm::make<Shared>();
  int failures = 0;

  // A bad counter rate stretches both the lock spin window and guest deadlines.
  timespec before, after;
  clock_gettime(CLOCK_MONOTONIC_RAW, &before);
  const auto start = commpage::absolute_time();
  usleep(100000);
  const auto elapsed = commpage::absolute_time() - start;
  clock_gettime(CLOCK_MONOTONIC_RAW, &after);
  const double wall = after.tv_sec - before.tv_sec + (after.tv_nsec - before.tv_nsec) / 1e9;
  const double guest = double(elapsed) / commpage::frequency();
  printf("clock: reported %llu Hz, selected %llu Hz, guest %.6f s, host %.6f s\n",
         (unsigned long long)commpage::reported_frequency(),
         (unsigned long long)commpage::host_frequency(), guest, wall);
  if (guest < wall * 0.98 || guest > wall * 1.02) failures++;

  // 1. Eight processes add to a counter under the lock.
  constexpr int kProcs = 8, kRounds = 200000;
  for (int p = 0; p < kProcs; ++p)
    if (fork() == 0) {
      for (int i = 0; i < kRounds; ++i) {
        shm::Hold h(s->lock);
        s->counter++;
      }
      _exit(0);
    }
  while (wait(nullptr) > 0) {}
  printf("exclusion: counter %llu of %d\n", (unsigned long long)s->counter, kProcs * kRounds);
  failures += s->counter != static_cast<uint64_t>(kProcs) * kRounds;

  // 2. The owner is killed holding the lock; three lockers wait for it.
  pid_t owner = fork();
  if (owner == 0) {
    s->lock.lock();
    s->held.store(1);
    pause();
    _exit(0);
  }
  while (!s->held.load()) usleep(1000);
  s->counter = 0;
  pid_t waiters[3];
  for (pid_t& w : waiters)
    if ((w = fork()) == 0) {
      {
        shm::Hold h(s->lock);
        s->counter++;
      }
      _exit(0);
    }
  usleep(300 * 1000);
  printf("while the owner lives: %llu lockers got in\n", (unsigned long long)s->counter);
  failures += s->counter != 0;
  double t = now();
  kill(owner, SIGKILL);  // not reaped yet: a zombie holds nothing either
  for (pid_t w : waiters) {
    int st;
    waitpid(w, &st, 0);
  }
  printf("after the owner is killed: %llu of 3 lockers got in, %.2f s\n", (unsigned long long)s->counter, now() - t);
  failures += s->counter != 3;
  waitpid(owner, nullptr, 0);

  // 3. fcntl's advisory locks: another guest process sees a lock's type, range and
  //    its owner's guest pid, not the host process id Linux reports.
  proc::init_first(1);  // this process is guest pid 1
  void* buf = mmap(reinterpret_cast<void*>(vm::kGuestLo), vm::kPage, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  g_lock_buf = static_cast<DFlock*>(buf);
  if (buf == MAP_FAILED || !vm::range_in_guest(reinterpret_cast<uint64_t>(buf), sizeof(DFlock))) {
    printf("no guest memory at %p: FAILED\n", buf);
    failures++;
  } else {
    char name[64] = "/tmp/locktestXXXXXX";
    int fd = mkstemp(name);
    if (fd < 0) {  // a phone's shell has no /tmp
      snprintf(name, sizeof name, "/data/local/tmp/locktestXXXXXX");
      fd = mkstemp(name);
    }
    DFlock held{10, 20, 0, kWrite, SEEK_SET};
    if (fd < 0 || guest_lock(fd, kSetlk, held).err) {
      printf("F_SETLK: FAILED\n");
      failures++;
    } else {
      check_query("F_GETLK: a held lock's type, range and owner's guest pid", nullptr, fd,
                  kGetlk, DFlock{0, 0, 0, kRead, SEEK_SET}, {kWrite, 1, 10, 20}, failures);
      // Unlock: the OFD query below must find only its lock.
      DFlock unlocked{0, 0, 0, kUnlock, SEEK_SET};
      guest_lock(fd, kSetlk, unlocked);
      int ofd = open(name, O_RDWR);
      DFlock ofd_held{0, 0, 0, kWrite, SEEK_SET};
      if (guest_lock(ofd, kOfdSetlk, ofd_held).err) {
        printf("F_OFD_SETLK: FAILED\n");
        failures++;
      } else {
        check_query("F_OFD_GETLK: no process named for an OFD lock", name, ofd, kOfdGetlk,
                    DFlock{0, 0, 0, kRead, SEEK_SET}, {kWrite, -1, 0, 0}, failures);
        check_timeout(fd, kSetlkwTimeout, failures);
        check_timeout(fd, kOfdSetlkwTimeout, failures);
        guest_lock(ofd, kOfdSetlk, unlocked);
      }
      check_query("F_GETLK: no lock when nothing holds one", nullptr, fd, kGetlk,
                  DFlock{0, 0, 0, kRead, SEEK_SET}, {kUnlock, 0, 0, 0}, failures);
      close(ofd);
    }
    if (fd >= 0) {
      close(fd);
      unlink(name);
    }
  }

  // 4. Concurrent near-capacity refills must see spares published by sibling refills
  //    rather than falsely declaring arena exhaustion.
  bool refill_ok = true;
  for (int trial = 0; trial < 8; ++trial) {
    fflush(stdout);
    pid_t runner = fork();
    if (runner == 0) {
      shm::init();
      auto* go = static_cast<std::atomic<uint32_t>*>(
          mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
      if (go == MAP_FAILED) _exit(2);
      go->store(0, std::memory_order_relaxed);
      // Reserve all but 4096 bytes (4 x 1024-byte blocks) of the 8 GiB virtual arena.
      void* pad = shm::alloc((8ull << 30) - 8192 - 16);
      if (!pad) _exit(2);
      pid_t racers[4];
      for (int i = 0; i < 4; ++i) {
        if ((racers[i] = fork()) == 0) {
          while (!go->load(std::memory_order_acquire)) {}
          void* p = shm::alloc(512);  // 1024-byte class (batch=4)
          if (!p) _exit(1);
          static_cast<volatile uint8_t*>(p)[0] = 0x5a;
          _exit(0);
        }
      }
      go->store(1, std::memory_order_release);
      int ok_children = 0;
      for (pid_t r : racers) {
        int st = 0;
        waitpid(r, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) ok_children++;
      }
      munmap(go, 4096);
      _exit(ok_children == 4 ? 0 : 1);
    }
    int st = 0;
    waitpid(runner, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) refill_ok = false;
  }
  if (!refill_ok) failures++;
  printf("near-capacity concurrent refill: %s\n", refill_ok ? "ok" : "FAILED");

  // 5. And the lock works afterwards.
  s->lock.lock();
  s->lock.unlock();

  // Missing counters must never request a severe pressure scan. Healthy
  // samples remain independent of extension counts and swap usage.
  const proc::MemoryPressure prior{80, false};
  if (!prior.sample(0, 0).incomplete || !prior.sample(100, -1).incomplete ||
      !prior.sample(100, 101).incomplete || prior.sample(10000, 0).level != 0 ||
      prior.sample(10000, 599).level != 5 || prior.sample(10000, 600).level != 6 ||
      prior.sample(10000, 1199).level != 11 || prior.sample(10000, 1200).level != 12 ||
      prior.sample(10000, 2500).level != 25 || prior.sample(10000, 3499).level != 34 ||
      prior.sample(10000, 10000).level != 100) {
    printf("host memory samples: FAILED\n");
    failures++;
  }

  // 6. Core macOS and iOS daemons are protected from memory-pressure shedding.
  const char* must_protect[] = {
      "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer",
      "/usr/libexec/hidd",
      "/usr/libexec/opendirectoryd",
      "/usr/libexec/diskarbitrationd",
      "/System/Library/CoreServices/logind",
      "/System/Library/CoreServices/iconservicesd",
      "/System/Library/CoreServices/launchservicesd",
      "/System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/CarbonCore.framework/Versions/A/Support/coreservicesd",
      "/usr/libexec/secinitd",
      "/System/Library/Frameworks/LocalAuthentication.framework/Support/coreauthd",
      "/usr/libexec/amfid",
      "/usr/libexec/pboard",
      "/usr/libexec/xpcproxy",
      "/usr/sbin/coreaudiod",
      "/usr/libexec/idroid-dns",
  };
  for (const char* p : must_protect) {
    if (!proc::is_protected_daemon(p)) {
      printf("protected_daemon(%s): FAILED (expected true)\n", p);
      failures++;
    }
  }
  const char* may_shed[] = {
      nullptr,
      "",
      "/usr/libexec/some_noncore_helper",
      "/System/Library/PrivateFrameworks/Foo.framework/XPCServices/bar",
  };
  for (const char* p : may_shed) {
    if (proc::is_protected_daemon(p)) {
      printf("protected_daemon(%s): FAILED (expected false)\n", p ? p : "null");
      failures++;
    }
  }
  // ZRAM-aware early-shed .appex eligibility (interactive extensions spared above 12%):
  if (!proc::is_early_shed_appex("/Applications/Weather.app/PlugIns/WeatherWidget.appex/WeatherWidget") ||
      !proc::is_early_shed_appex("/System/Library/ExtensionKit/Extensions/CollectionsPoster.appex/CollectionsPoster") ||
      !proc::is_early_shed_appex("/System/Library/PrivateFrameworks/Wallpaper.framework/PlugIns/WallpaperExtension.appex/WallpaperExtension") ||
      !proc::is_early_shed_appex("/Applications/Clock.app/PlugIns/ClockComplication.appex/ClockComplication")) {
    printf("is_early_shed_appex(widget/poster/wallpaper/complication): FAILED (expected true)\n");
    failures++;
  }
  if (proc::is_early_shed_appex(nullptr) ||
      proc::is_early_shed_appex("") ||
      proc::is_early_shed_appex("/Applications/iDroidAssistant.app/PlugIns/Share.appex/Share") ||
      proc::is_early_shed_appex("/Applications/iDroidAssistant.app/PlugIns/Folder.appex/Folder") ||
      proc::is_early_shed_appex("/System/Library/Frameworks/WebKit.framework/XPCServices/com.apple.WebKit.WebContent.appex/com.apple.WebKit.WebContent") ||
      proc::is_early_shed_appex("/Applications/MobileSafari.app/MobileSafari")) {
    printf("is_early_shed_appex(interactive/webkit/app): FAILED (expected false)\n");
    failures++;
  }
  // Early shedding stops at the live extension threshold. Under low memory
  // the full batch is available even when no extensions were counted.
  auto check_budget = [&](long total, long available, long swap, long free_swap, int live, int want) {
    const int got = proc::shed_budget(total, available, swap, free_swap, live);
    if (got != want) {
      printf("shed_budget(%ld, %ld, %ld, %ld, %d): FAILED (got %d, expected %d)\n",
             total, available, swap, free_swap, live, got, want);
      failures++;
    }
  };
  check_budget(0, 0, 0, 0, 100, 0);
  check_budget(16000000, 1600000, 0, 0, 0, 8);
  check_budget(16000000, 960000, 0, 0, 0, 8);  // exactly 6%
  check_budget(16000000, 959999, 0, 0, 0, 16);
  check_budget(7594836, 1139225, 0, 0, 0, 8);  // 15% on an 8 GB host is below the 1.2 GB floor
  check_budget(15447572, 2317135, 0, 0, 0, 0);
  check_budget(16000000, 3520000, 16000000, 12000001, 17, 0);  // one KiB below 25% swap used
  check_budget(16000000, 3520000, 16000000, 12000000, 17, 1);
  check_budget(15447572, 3423420, 16777212, 4600000, 16, 0);
  check_budget(16000000, 3520000, 16000000, 12000000, 20, 4);
  check_budget(16000000, 3520000, 16000000, 12000000, 33, 8);
  check_budget(16000000, 3520000, 0, 0, 32, 0);
  check_budget(16000000, 3520000, 0, 0, 33, 1);
  check_budget(16000000, 3520000, 0, 0, 48, 8);
  check_budget(16000000, 5600000, 16000000, 8000000, 48, 0);  // 35% available
  // Levels by host memory: unchanged where it is ample, floored in bytes on an 8 GB phone.
  {
    const proc::ShedLevels big = proc::shed_levels(15447572);  // a 16 GB phone
    const proc::ShedLevels mid = proc::shed_levels(11300000);  // a 12 GB phone
    if (big.ondemand_pct != 12 || big.interactive_pct != 12 || big.severe_pct != 6 ||
        mid.ondemand_pct != 12 || mid.interactive_pct != 12 || mid.severe_pct != 6) {
      printf("shed_levels(16 GB, 12 GB): FAILED (expected the original 12/12/6)\n");
      failures++;
    }
    const proc::ShedLevels small = proc::shed_levels(7594836);  // a Galaxy A56 (8 GB)
    if (small.ondemand_pct != 17 || small.interactive_pct != 12 || small.severe_pct != 9) {
      printf("shed_levels(8 GB): FAILED (got %ld/%ld/%ld, expected 17/12/9)\n", small.ondemand_pct,
             small.interactive_pct, small.severe_pct);
      failures++;
    }
    const proc::ShedLevels tiny = proc::shed_levels(3700000);  // a 4 GB phone
    if (tiny.ondemand_pct != 34 || tiny.severe_pct != 11) {
      printf("shed_levels(4 GB): FAILED (got %ld/%ld, expected 34/11: severe stays under 12)\n",
             tiny.ondemand_pct, tiny.severe_pct);
      failures++;
    }
    // 8 GB at 15% (1.1 GB available): idle widgets go whatever their number, but an
    // interactive extension in use (a Share sheet confirming an IPA, Files reading an
    // Android folder) and the WebKit helper of the page in use stay, as on a larger host.
    const char* widget = "/private/var/containers/Bundle/Application/X/Weather.app/PlugIns/WeatherWidget.appex/WeatherWidget";
    const char* share = "/private/var/containers/Bundle/Application/X/iDroid.app/PlugIns/Share.appex/Share";
    const char* folder = "/Applications/Files.app/PlugIns/Folder.appex/Folder";
    const char* webkit = "/System/Library/ExtensionKit/Extensions/com.apple.WebKit.WebContent.appex/com.apple.WebKit.WebContent";
    const char* daemon = "/usr/libexec/duetexpertd";
    const char* image = "/System/Library/ExtensionKit/Extensions/WallpaperImageExtension.appex/Contents/MacOS/WallpaperImageExtension";
    const char* aerial = "/System/Library/ExtensionKit/Extensions/WallpaperAerialsExtension.appex/Contents/MacOS/WallpaperAerialsExtension";
    const char* app = "/Applications/MobileSafari.app/MobileSafari";
    struct {
      const char* path;
      long pct;
      int want;
    } cases[] = {
        {widget, 15, 0}, {share, 15, -1}, {folder, 15, -1}, {webkit, 15, -1}, {daemon, 15, -1},
        {image, 33, -1}, {aerial, 33, -1}, {image, 11, 0}, {aerial, 11, 0},
        {share, 11, 0},  {folder, 11, 0}, {webkit, 11, -1}, {daemon, 11, -1},
        {webkit, 8, 1},  {daemon, 8, 1},  {app, 8, -1},     {widget, 8, 0},
    };
    for (const auto& c : cases) {
      int got = proc::shed_tier(c.path, c.pct, small);
      if (got != c.want) {
        printf("shed_tier(8 GB, %ld%%, %s): FAILED (got %d, expected %d)\n", c.pct, c.path, got, c.want);
        failures++;
      }
    }
    // A 16 GB host still keeps WebKit until 6%.
    if (proc::shed_tier(webkit, 8, big) != -1 || proc::shed_tier(webkit, 5, big) != 1) {
      printf("shed_tier(16 GB, WebKit at 8%% and 5%%): FAILED\n");
      failures++;
    }
  }

  // 7. shm::quiesce_others() drains active sibling shm::Lock holders (including nested
  //    locks and arena allocations) before _exit(), without stalling on a sibling blocked
  //    on a lock held by another process, and shm::reset_after_fork() clears it in a child.
  struct QuiesceShared {
    shm::Lock outer;
    shm::Lock inner;
    shm::Lock blocked;
    uint64_t a;
    uint64_t b;
    std::atomic<uint32_t> ready;
    std::atomic<uint32_t> waiter_started;
    std::atomic<uint32_t> wake_word;
  };
  QuiesceShared* qs = shm::make<QuiesceShared>();
  const int recoveries_before = g_recoveries.load(std::memory_order_relaxed);
  constexpr int kExitRounds = 40;
  int quiesce_ok = 0;
  bool torn_state = false;
  double qt0 = now();
  for (int round = 0; round < kExitRounds; ++round) {
    qs->ready.store(0, std::memory_order_relaxed);
    qs->waiter_started.store(0, std::memory_order_relaxed);
    const uint64_t prev_a = qs->a;
    qs->blocked.lock();
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
      shm::reset_after_fork();
      auto hammer = [](void* arg) -> void* {
        auto* st = static_cast<QuiesceShared*>(arg);
        bool signaled = false;
        while (true) {
          shm::Hold h1(st->outer);
          st->a++;
          {
            shm::Hold h2(st->inner);
            void* tmp = shm::alloc(64);
            shm::free(tmp);
            for (int k = 0; k < 256; ++k) asm volatile("yield");
          }
          st->b++;
          if (!signaled) {
            signaled = true;
            st->ready.fetch_add(1, std::memory_order_release);
          }
        }
        return nullptr;
      };
      auto waiter = [](void* arg) -> void* {
        auto* st = static_cast<QuiesceShared*>(arg);
        st->waiter_started.store(1, std::memory_order_release);
        shm::Hold hb(st->blocked);
        return nullptr;
      };
      pthread_t threads[4];
      for (int i = 0; i < 3; ++i) {
        if (pthread_create(&threads[i], nullptr, hammer, qs) != 0) _exit(2);
      }
      if (pthread_create(&threads[3], nullptr, waiter, qs) != 0) _exit(2);
      while (qs->ready.load(std::memory_order_acquire) < 3 ||
             qs->waiter_started.load(std::memory_order_acquire) == 0) {
        usleep(100);
      }
      usleep(500);
      shm::quiesce_others();
      _exit(0);
    }
    int st = 0;
    waitpid(child, &st, 0);
    qs->blocked.unlock();
    {
      shm::Hold h1(qs->outer);
      shm::Hold h2(qs->inner);
      void* p = shm::alloc(64);
      shm::free(p);
      if (qs->a != qs->b) torn_state = true;
      if (WIFEXITED(st) && WEXITSTATUS(st) == 0 && qs->a == qs->b && qs->a > prev_a) {
        quiesce_ok++;
      }
    }
  }
  const int quiesce_recoveries = g_recoveries.load(std::memory_order_relaxed) - recoveries_before;
  printf("quiesce_others: %d/%d rounds ok, %llu ops, torn=%d, recoveries=%d, %.2f s\n",
         quiesce_ok, kExitRounds, (unsigned long long)qs->a, torn_state ? 1 : 0,
         quiesce_recoveries, now() - qt0);
  if (quiesce_ok != kExitRounds || torn_state || quiesce_recoveries != 0) failures++;

  // Verify shm::QuiesceGuard lets deferred post-unlock wakeups reach a surviving process
  // before the sibling parks and the exiting process terminates.
  qs->ready.store(0, std::memory_order_relaxed);
  qs->wake_word.store(0, std::memory_order_relaxed);
  fflush(stdout);
  pid_t recv_proc = fork();
  if (recv_proc == 0) {
    while (qs->wake_word.load(std::memory_order_acquire) == 0) {
      if (!shm::wait(&qs->wake_word, 0, 2000000000LL)) _exit(1);
    }
    _exit(qs->wake_word.load(std::memory_order_acquire) == 1 ? 0 : 1);
  }
  pid_t send_proc = fork();
  if (send_proc == 0) {
    auto deferred_sender = [](void* arg) -> void* {
      auto* st = static_cast<QuiesceShared*>(arg);
      st->outer.lock();
      st->ready.store(1, std::memory_order_release);
      usleep(3000);  // hold outer while main thread enters quiesce_others()
      {
        shm::QuiesceGuard guard;
        st->outer.unlock();
        usleep(2000);  // post-unlock deferred work must complete before parking
        st->wake_word.store(1, std::memory_order_release);
        shm::futex_wake_all(&st->wake_word);
      }
      return nullptr;
    };
    pthread_t th;
    if (pthread_create(&th, nullptr, deferred_sender, qs) != 0) _exit(2);
    while (qs->ready.load(std::memory_order_acquire) == 0) usleep(100);
    shm::quiesce_others();
    _exit(0);
  }
  int send_st = 0, recv_st = 0;
  waitpid(send_proc, &send_st, 0);
  waitpid(recv_proc, &recv_st, 0);
  const bool deferred_ok = WIFEXITED(send_st) && WEXITSTATUS(send_st) == 0 &&
                           WIFEXITED(recv_st) && WEXITSTATUS(recv_st) == 0 &&
                           qs->wake_word.load(std::memory_order_acquire) == 1;
  printf("quiesce_guard deferred wake: %s\n", deferred_ok ? "ok" : "FAILED");
  if (!deferred_ok) failures++;

  // Verify wake relay when an exiting process's blocked waiter competes with a surviving
  // process waiting on the same contended shm::Lock.
  const int relay_recoveries_before = g_recoveries.load(std::memory_order_relaxed);
  constexpr int kRelayRounds = 12;
  int relay_ok = 0;
  for (int round = 0; round < kRelayRounds; ++round) {
    qs->waiter_started.store(0, std::memory_order_relaxed);
    qs->ready.store(0, std::memory_order_relaxed);
    qs->blocked.lock();
    fflush(stdout);
    pid_t exiting = fork();
    if (exiting == 0) {
      shm::reset_after_fork();
      auto blocked_sib = [](void* arg) -> void* {
        auto* st = static_cast<QuiesceShared*>(arg);
        st->waiter_started.store(1, std::memory_order_release);
        shm::Hold hb(st->blocked);
        return nullptr;
      };
      pthread_t th;
      if (pthread_create(&th, nullptr, blocked_sib, qs) != 0) _exit(2);
      while (qs->waiter_started.load(std::memory_order_acquire) == 0) usleep(100);
      usleep(2000);
      shm::quiesce_others();
      usleep(3000);  // keep exiting process briefly alive so sibling can consume & relay wake
      _exit(0);
    }
    pid_t survivor = fork();
    if (survivor == 0) {
      shm::reset_after_fork();
      const int child_rec_before = g_recoveries.load(std::memory_order_relaxed);
      qs->ready.store(1, std::memory_order_release);
      {
        shm::Hold hb(qs->blocked);
        qs->a++;
        qs->b++;
      }
      _exit(g_recoveries.load(std::memory_order_relaxed) == child_rec_before ? 0 : 3);
    }
    while (qs->waiter_started.load(std::memory_order_acquire) == 0 ||
           qs->ready.load(std::memory_order_acquire) == 0) {
      usleep(100);
    }
    usleep(3000);
    qs->blocked.unlock();
    int est = 0, sst = 0;
    waitpid(exiting, &est, 0);
    waitpid(survivor, &sst, 0);
    {
      shm::Hold hb(qs->blocked);
    }
    if (WIFEXITED(est) && WEXITSTATUS(est) == 0 && WIFEXITED(sst) && WEXITSTATUS(sst) == 0) {
      relay_ok++;
    }
  }
  const int relay_recoveries = g_recoveries.load(std::memory_order_relaxed) - relay_recoveries_before;
  printf("quiesce wake relay: %d/%d rounds ok, recoveries=%d\n",
         relay_ok, kRelayRounds, relay_recoveries);
  if (relay_ok != kRelayRounds || relay_recoveries != 0 || qs->a != qs->b) failures++;

  // Verify shm::reset_after_fork() lets a child forked from an exiting parent acquire locks.
  const uint64_t before_reset = qs->a;
  bool reset_ok = false;
  fflush(stdout);
  pid_t mid = fork();
  if (mid == 0) {
    shm::quiesce_others();
    pid_t grand = fork();
    if (grand == 0) {
      shm::reset_after_fork();
      {
        shm::Hold h(qs->outer);
        qs->a++;
        qs->b++;
      }
      _exit(0);
    }
    int gst = 0;
    waitpid(grand, &gst, 0);
    _exit(WIFEXITED(gst) && WEXITSTATUS(gst) == 0 ? 0 : 1);
  }
  int mst = 0;
  waitpid(mid, &mst, 0);
  const int reset_rec_before = g_recoveries.load(std::memory_order_relaxed);
  {
    shm::Hold h(qs->outer);
  }
  reset_ok = WIFEXITED(mst) && WEXITSTATUS(mst) == 0 &&
             qs->a == before_reset + 1 && qs->a == qs->b &&
             g_recoveries.load(std::memory_order_relaxed) == reset_rec_before;
  printf("reset_after_fork: %s\n", reset_ok ? "ok" : "FAILED");
  if (!reset_ok) failures++;

  // 8. idroid::Lock preserves host errno across uncontended and contended/interrupted waits.
  test_kernel_lock_errno(failures);

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
