// SPDX-License-Identifier: GPL-3.0-or-later

// Reuse only the host stubs. Both snapshots run the real public memobj APIs.
#define main existing_memobjtest_main
#include "memobjtest.cpp"
#undef main

enum class PageRead { kNormal, kDenied, kInterruptedShort, kError, kSwap, kWriter, kFileRemap };
static PageRead page_read = PageRead::kNormal;
static int pagemap_fd = -1, pagemap_calls = 0, replacement_fd = -1;
static uint64_t source_addr = 0, source_len = 0, host_page = 0;
static bool changed_source = false;

static int snapshot_open(const char* path, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, int));
    va_end(ap);
  }
  const bool pm = !strcmp(path, "/proc/self/pagemap");
  bool denied = page_read == PageRead::kDenied;
#ifdef MEMOBJ_SPARSE_TEST_DENY_PAGEMAP
  denied = true;
#endif
  if (pm && denied) {
    ++pagemap_calls;
    errno = EACCES;
    return -1;
  }
  int fd = ::open(path, flags, mode);
  if (pm) pagemap_fd = fd;
  return fd;
}

static ssize_t snapshot_pread(int fd, void* bytes, size_t size, off_t off) {
  if (fd != pagemap_fd || fd < 0) return ::pread(fd, bytes, size, off);
  const int call = ++pagemap_calls;
  if ((page_read == PageRead::kInterruptedShort && call == 1) ||
      (page_read == PageRead::kError && call == 2)) {
    errno = page_read == PageRead::kError ? EIO : EINTR;
    return -1;
  }
  if (page_read == PageRead::kInterruptedShort && call == 2) size /= 2;
  // Ensure the second-call EIO is reached even if the range fits one batch.
  if (page_read == PageRead::kError && call == 1) size = std::min<size_t>(size, sizeof(uint64_t));
  const ssize_t n = ::pread(fd, bytes, size, off);
  if (n > 0 && call == 1) {
    if (page_read == PageRead::kSwap) {
      // Only classification is synthetic: the real nonzero source page must be copied
      // when bit 62 replaces bit 63, even without swap configured on the runner.
      auto* entries = static_cast<uint64_t*>(bytes);
      entries[0] = (entries[0] & ~(1ull << 63)) | (1ull << 62);
    } else if (page_read == PageRead::kWriter) {
      pthread_t writer;
      if (pthread_create(&writer, nullptr, +[](void*) -> void* {
            *reinterpret_cast<volatile uint8_t*>(source_addr + 2 * host_page) = 0xa7;
            return nullptr;
          }, nullptr)) fatal("start sparse snapshot writer");
      pthread_join(writer, nullptr);
      changed_source = true;
    } else if (page_read == PageRead::kFileRemap) {
      memobj::on_unmap(source_addr, source_len);
      if (mmap(reinterpret_cast<void*>(source_addr), source_len, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_FIXED, replacement_fd, 0) == MAP_FAILED)
        fatal("replace sparse source with a file");
      memobj::bump_maps_gen();
      changed_source = true;
    }
  }
  return n;
}

// Interpose only this translation unit, without a production hook.
#define open snapshot_open
#define pread snapshot_pread
#ifndef MEMOBJ_SPARSE_SOURCE
#define MEMOBJ_SPARSE_SOURCE "../../kernel/memobj.cpp"
#endif
#include MEMOBJ_SPARSE_SOURCE
#undef open
#undef pread

static bool readable_pagemap(uint64_t addr, uint64_t page) {
  int fd = snapshot_open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  uint64_t entry = 0;
  bool ok = fd >= 0 && snapshot_pread(fd, &entry, sizeof entry,
                                      static_cast<off_t>(addr / page * sizeof entry)) == sizeof entry;
  if (fd >= 0) close(fd);
  pagemap_fd = -1;
  return ok;
}

static bool bound_huge_pages(uint64_t addr, uint64_t len) {
#ifdef MEMOBJ_SPARSE_TEST_NO_THP_ADVICE
  errno = EINVAL;
  int result = -1;
#else
  int result = madvise(reinterpret_cast<void*>(addr), len, MADV_NOHUGEPAGE);
#endif
  if (result != 0)
    fprintf(stderr, "sparse fixture: THP advice unavailable (%d); exact hole-allocation assertion omitted\n", errno);
  return result == 0;
}

int main(int argc, char**) {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[4096];
  int count = snprintf(root, sizeof root, "%s/memobj-sparse.XXXXXX", tmp);
  if (count < 0 || static_cast<size_t>(count) >= sizeof root)
    fatal("sparse temporary root path too long");
  if (!mkdtemp(root)) fatal("make sparse snapshot directory");
  count = snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/shm", root);
  if (count < 0 || static_cast<size_t>(count) >= sizeof path::g_shm_dir) {
    rmdir(root);
    fatal("sparse shared-memory path too long");
  }
  if (mkdir(path::g_shm_dir, 0700) != 0) {
    rmdir(root);
    fatal("make sparse shared-memory directory");
  }
  shm::init();
  memobj::init();
  struct sigaction sa {};
  sa.sa_sigaction = segv_handler;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, nullptr);
  const uint64_t hpage = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
  constexpr uint64_t src = 0x402000000ull, dst = 0x404000000ull, len = 8 << 20;
  host_page = hpage;
  source_addr = src;
  source_len = len;
  const bool pagemap_ok = readable_pagemap(src, hpage);
  if (!pagemap_ok)
    fprintf(stderr, "sparse fixture: pagemap unavailable; retaining byte, CoW and denied-access checks\n");
  for (PageRead mode : {PageRead::kNormal, PageRead::kDenied, PageRead::kInterruptedShort,
                        PageRead::kError, PageRead::kSwap, PageRead::kWriter, PageRead::kFileRemap}) {
    if (argc > 1 && mode != PageRead::kNormal) break;  // fixed old-code allocation control
    if (!pagemap_ok && mode != PageRead::kNormal && mode != PageRead::kDenied) {
      fprintf(stderr, "sparse fixture: pagemap-dependent injection mode %d skipped\n", static_cast<int>(mode));
      continue;
    }
    for (bool entry : {true, false}) {
      page_read = mode;
      pagemap_fd = -1;
      pagemap_calls = 0;
      changed_source = false;
      if (mmap(reinterpret_cast<void*>(src), len, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        fatal("map sparse snapshot source");
      // Bound this fixture's initial population independently of the runner's THP policy.
      const bool bounded_holes = bound_huge_pages(src, len);
      const uint64_t offsets[] = {0, std::min<uint64_t>(511, len / hpage / 2) * hpage, len - hpage};
      for (uint64_t off : offsets) *reinterpret_cast<uint8_t*>(src + off) = 0x69;
      if (mode == PageRead::kFileRemap) {
        replacement_fd = static_cast<int>(syscall(SYS_memfd_create, "snapshot-source", 1));
        if (replacement_fd < 0 || ftruncate(replacement_fd, len)) fatal("create replacement file");
        const uint8_t tag = 0x69, extra = 0xa7;
        for (uint64_t off : offsets)
          if (pwrite(replacement_fd, &tag, 1, off) != 1) fatal("populate replacement file");
        if (pwrite(replacement_fd, &extra, 1, 2 * hpage) != 1) fatal("populate replacement hole");
      }

      uint64_t id = 0, size = len, mapped = dst;
      uint32_t port = 0;
      if (entry) {
        if (memobj::make_entry(&size, src, PROT_READ | PROT_WRITE | 0x200000u, 0, &port) ||
            ipc::kobject_of(port, &id) != mig::Kobj::kMemEntry ||
            memobj::map_entry(id, &mapped, len, 0, 0, 0, true,
                              PROT_READ | PROT_WRITE))
          fatal("make sparse VM_COPY snapshot");
      } else {
        if (mmap(reinterpret_cast<void*>(dst), len, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED ||
            memobj::vm_copy(src, len, dst)) fatal("make sparse vm_copy snapshot");
        // The fixture includes production memobj.cpp: inspect its existing LocalMap.
        // No dependency on the separate public pinned-snapshot API contribution.
        memobj::LocalMap snapshot;
        if (!memobj::find_local_covering(dst, len, &snapshot)) fatal("find sparse snapshot");
        id = static_cast<uint64_t>(snapshot.entry_id);
      }

      // Observe physical backing allocation BEFORE reading any snapshot holes.
      int fd = memobj::fd_for(static_cast<int>(id), true);
      struct stat st {};
      if (fd < 0 || fsync(fd) || fstat(fd, &st)) fatal("stat sparse snapshot backing");
      close(fd);
      const uint64_t allocated = static_cast<uint64_t>(st.st_blocks) * 512;
      pagemap_fd = -1;
      printf("sparse %s mode=%d bytes=%llu allocated=%llu populated=%llu\n",
             entry ? "VM_COPY" : "vm_copy", static_cast<int>(mode), (unsigned long long)len,
             (unsigned long long)allocated, (unsigned long long)(3 * hpage));
      if (pagemap_ok && bounded_holes &&
          (mode == PageRead::kNormal || mode == PageRead::kInterruptedShort || mode == PageRead::kSwap))
        check(allocated < len / 4, entry ? "VM_COPY keeps untouched anonymous holes sparse"
                                        : "vm_copy keeps untouched anonymous holes sparse");
      if (mode != PageRead::kNormal)
        check(pagemap_calls > 0, "fallback/classification control reached real pagemap boundary");
      if (mode == PageRead::kError || mode == PageRead::kInterruptedShort)
        check(pagemap_calls >= (mode == PageRead::kError ? 2 : 3),
              "I/O error and EINTR/short-read controls actually ran");
      if (mode == PageRead::kWriter || mode == PageRead::kFileRemap)
        check(changed_source, "concurrent change ran after absent PTEs were captured");
      bool exact = true;
      for (uint64_t off = 0; off < len; ++off) {
        const uint8_t want = off == offsets[0] || off == offsets[1] || off == offsets[2] ? 0x69
                             : changed_source && off == 2 * hpage ? 0xa7 : 0;
        if (*reinterpret_cast<const uint8_t*>(dst + off) != want) exact = false;
      }
      check(exact, entry ? "VM_COPY preserves all populated and zero bytes"
                        : "vm_copy preserves all populated and zero bytes");
      *reinterpret_cast<volatile uint8_t*>(src + hpage) = 0xa7;
      *reinterpret_cast<volatile uint8_t*>(dst) = 0x3c;
      check(*reinterpret_cast<const uint8_t*>(dst + hpage) == 0 &&
                *reinterpret_cast<const uint8_t*>(src) == 0x69,
            entry ? "VM_COPY retains bidirectional CoW isolation"
                  : "vm_copy retains bidirectional CoW isolation");
      vm::release(src, len);
      vm::release(dst, len);
      if (port) ipc::port_deallocate(port);
      if (replacement_fd >= 0) close(replacement_fd);
      replacement_fd = -1;
      memobj::collect_unlocked();
    }
  }
  if (argc == 1) {
    page_read = PageRead::kNormal;
    for (int kind : {0, 1, 2}) {  // unfaulted file, shared anonymous, initialized anonymous zeros
      int file = -1;
      int flags = MAP_FIXED | (kind == 1 ? MAP_SHARED : MAP_PRIVATE);
      if (kind == 0) {
        file = static_cast<int>(syscall(SYS_memfd_create, "snapshot-file-control", 1));
        const uint8_t tag = 0x69;
        if (file < 0 || ftruncate(file, len) || pwrite(file, &tag, 1, len - hpage) != 1)
          fatal("populate unfaulted file control");
      } else {
        flags |= MAP_ANONYMOUS;
      }
      if (mmap(reinterpret_cast<void*>(src), len, PROT_READ | PROT_WRITE, flags, file, 0) == MAP_FAILED)
        fatal("map snapshot classification control");
      if (kind == 2) {
        (void)bound_huge_pages(src, len);
        memset(reinterpret_cast<void*>(src), 0, len);
      }
      uint64_t size = len, id = 0, mapped = dst;
      uint32_t port = 0;
      pagemap_fd = -1;
      pagemap_calls = 0;
      if (memobj::make_entry(&size, src, PROT_READ | PROT_WRITE | 0x200000u, 0, &port) ||
          ipc::kobject_of(port, &id) != mig::Kobj::kMemEntry ||
          memobj::map_entry(id, &mapped, len, 0, 0, 0, true, PROT_READ | PROT_WRITE))
        fatal("capture snapshot classification control");
      pagemap_fd = -1;
      if (kind != 2 || pagemap_ok)
        check(kind == 2 ? pagemap_calls > 0 : pagemap_calls == 0,
              "only private anonymous classification uses pagemap");
      int fd = memobj::fd_for(static_cast<int>(id), true);
      struct stat st {};
      if (fd < 0 || fsync(fd) || fstat(fd, &st)) fatal("stat classification snapshot");
      close(fd);
      check(static_cast<uint64_t>(st.st_blocks) * 512 >= len,
            "file/shared fallback and populated zero pages retain full copies");
      bool exact = true;
      for (uint64_t off = 0; off < len; ++off) {
        const uint8_t want = kind == 0 && off == len - hpage ? 0x69 : 0;
        if (*reinterpret_cast<const uint8_t*>(dst + off) != want) exact = false;
      }
      check(exact, "classification controls preserve every byte, including absent file PTEs");
      vm::release(src, len);
      vm::release(dst, len);
      ipc::port_deallocate(port);
      if (file >= 0) close(file);
      memobj::collect_unlocked();
    }
  }
  cleanup_dir(path::g_shm_dir);
  if (rmdir(root)) fatal("remove sparse snapshot directory");
  printf("memobjsparsetest: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
