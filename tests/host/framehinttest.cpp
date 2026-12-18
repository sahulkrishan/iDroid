// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the frame hint's timing, thread selection and fallback on service refusal.
//   scripts/test-host.sh
#include <pthread.h>

#include <cstdarg>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "../../gpu/host/frame_hint.hpp"

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

namespace {

// What the test's hint service is: its cap, the sessions it takes, and this process's threads.
struct Fake {
  std::vector<int32_t> threads;
  std::vector<int32_t> workers;  // the library's background threads among them
  std::vector<int32_t> window;   // the library's window thread among them
  std::vector<int32_t> frame;    // the core translation/display threads among them
  std::vector<int32_t> vgpu;     // the frame-critical vGPU control/queue/lane/surface threads
  int32_t self = 0;
  int64_t now = 0;
  int cap = 0;                                        // 0: no advertised limit
  int64_t rate = 16666666;                            // the preferred update rate (-1: no HAL)
  size_t refuse_above = static_cast<size_t>(-1);      // sessions over more threads are refused
  int32_t refuse_tid = 0;                             // if present in tids, refuse create/setThreads
  bool drop_refused_tid_on_next_scan = false;         // remove refuse_tid after first refusal
  int creates = 0, sets = 0, closes = 0, scans = 0;
  std::vector<int64_t> targets, reports;
  struct WorkloadIncrease {
    bool cpu;
    bool gpu;
    std::string name;
  };
  std::vector<WorkloadIncrease> workload_increases;
  std::vector<size_t> asked;                        // each session's threads, as asked for
  std::vector<std::vector<int32_t>> made;           // each create attempt
  std::vector<std::vector<int32_t>> set_to;         // each setThreads'
  std::vector<std::string> log;
  std::map<int32_t, std::string> guests;  // iOS's threads that stand, by id, with their names
  bool refuse_guests = false;             // a session with any of them in it is refused
  int guest_reads = 0;                    // names of iOS's threads read
};

Fake* g;

std::vector<int32_t> seam_threads() { ++g->scans; return g->threads; }
int64_t seam_now() { return g->now; }
int32_t seam_self() { return g->self; }
FrameHint::ThreadKind seam_thread_kind(int32_t tid) {
  for (int32_t window : g->window)
    if (window == tid) return FrameHint::ThreadKind::kWindow;
  for (int32_t frame : g->frame)
    if (frame == tid) return FrameHint::ThreadKind::kFrame;
  for (int32_t vgpu : g->vgpu)
    if (vgpu == tid) return FrameHint::ThreadKind::kVgpu;
  for (int32_t worker : g->workers)
    if (worker == tid) return FrameHint::ThreadKind::kLibrary;
  return FrameHint::ThreadKind::kHost;
}
bool has_refused_tid(const int32_t* tids, size_t size) {
  for (size_t i = 0; i < size; ++i)
    if (g->refuse_guests && g->guests.count(tids[i])) return true;
  if (!g->refuse_tid) return false;
  for (size_t i = 0; i < size; ++i)
    if (tids[i] == g->refuse_tid) return true;
  return false;
}
bool seam_guest_comm(int32_t tid, char (&comm)[64]) {
  ++g->guest_reads;
  auto it = g->guests.find(tid);
  if (it == g->guests.end()) return false;
  snprintf(comm, sizeof comm, "%s\n", it->second.c_str());
  return true;
}
void* seam_create(void*, const int32_t* tids, size_t size, int64_t) {
  ++g->creates;
  g->asked.push_back(size);
  g->made.emplace_back(tids, tids + size);
  if (has_refused_tid(tids, size)) {
    if (g->drop_refused_tid_on_next_scan) {
      g->threads.erase(std::remove(g->threads.begin(), g->threads.end(), g->refuse_tid),
                       g->threads.end());
      g->drop_refused_tid_on_next_scan = false;
    }
    return nullptr;
  }
  return size > g->refuse_above ? nullptr : static_cast<void*>(g);
}
int seam_update_target(void*, int64_t target) { g->targets.push_back(target); return 0; }
int seam_report(void*, int64_t actual) { g->reports.push_back(actual); return 0; }
void seam_close(void*) { ++g->closes; }
int seam_set_threads(void*, const pid_t* tids, size_t size) {
  ++g->sets;
  g->set_to.emplace_back(tids, tids + size);
  if (has_refused_tid(tids, size)) {
    if (g->drop_refused_tid_on_next_scan) {
      g->threads.erase(std::remove(g->threads.begin(), g->threads.end(), g->refuse_tid),
                       g->threads.end());
      g->drop_refused_tid_on_next_scan = false;
    }
    return -1;
  }
  return size > g->refuse_above ? -1 : 0;
}
int seam_max_threads(void*) { return g->cap; }
int seam_notify_workload_increase(void*, bool cpu, bool gpu, const char* name) {
  g->workload_increases.push_back({cpu, gpu, name ? name : ""});
  return 0;
}
int64_t seam_preferred_rate(void*) { return g->rate; }

void seam_say(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  g->log.push_back(line);
}

FrameHint::Seams test_seams() {
  FrameHint::Seams seams;
  seams.threads = seam_threads;
  seams.now = seam_now;
  seams.self = seam_self;
  seams.thread_kind = seam_thread_kind;
  seams.guest_comm = seam_guest_comm;
  seams.create = seam_create;
  seams.update_target = seam_update_target;
  seams.report = seam_report;
  seams.close = seam_close;
  seams.set_threads = seam_set_threads;
  seams.max_threads = seam_max_threads;
  seams.notify_workload_increase = seam_notify_workload_increase;
  seams.preferred_rate = seam_preferred_rate;
  return seams;
}

size_t logged(const char* text) {
  size_t n = 0;
  for (const std::string& line : g->log)
    if (line.find(text) != std::string::npos) ++n;
  return n;
}

// A second of a frame stream: a 5 ms frame against 120 Hz's target.
void second(FrameHint& hint) {
  g->now += 1000000000;
  hint.report(5000000, 8333333);
}

void test_frame_policy() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102, 103};
  fake.cap = 1;
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(5000000, 8000000);
  check(fake.asked == std::vector<size_t>({3}), "ordinary session takes all threads despite a smaller graphics cap");
  fake.now = 250000000;
  hint.report(4000000, 8000000);
  fake.now += 250000001;
  hint.report(3000000, 8000000);
  fake.now += 10000000;
  hint.report(3000000, 16000000);
  check(fake.targets == std::vector<int64_t>({6000000, 12000000}), "target follows 75% of the frame period");
  check(fake.reports == std::vector<int64_t>({5000000, 4000000, 12000000, 3000000}),
        "only the first frame after more than 250 ms idle gets a boost");
  fake.now = 1999999999;
  hint.report(5000000, 16000000);
  check(fake.scans == 1 && logged("longest 5.0") == 1, "scan immediately and log measured frame times");
  fake.now++;
  hint.report(5000000, 16000000);
  check(fake.scans == 2 && fake.sets == 0, "refresh at two seconds with no change to the session");
}

void test_reporter_moves() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102, 103, 104, 105};
  fake.window = {105};
  fake.self = 101;
  fake.refuse_above = fake.cap = 3;
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  fake.self = 104;
  second(hint);
  check(fake.sets == 0, "a reporter handoff respects the scan interval");
  second(hint);
  check(fake.sets == 1 && fake.set_to.back() == std::vector<int32_t>({104, 105, 101}),
        "a different reporter joins the capped set without changing the process roster");
  fake.refuse_above = 0;
  fake.self = 103;
  for (int i = 0; i < 6; ++i) second(hint);
  check(fake.sets == 2 && fake.closes == 0 && fake.reports.size() == 9,
        "a refused reporter update keeps reporting without retrying every scan");
}

void test_reporter_after_worker_rename() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102, 103, 104};
  fake.self = 101;
  fake.refuse_above = fake.cap = 3;
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  fake.workers = {102};
  fake.self = 104;
  second(hint);
  second(hint);
  check(fake.sets == 1 && fake.set_to.back() == std::vector<int32_t>({104, 101, 103}),
        "renaming a selected worker allows an equal-sized reporter handoff");
}

void test_cap_after_refusal() {
  Fake fake;
  g = &fake;
  fake.self = 130;
  fake.cap = 5;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 146; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({32, 5}),
        "try the advertised five after 32 of the 46 were refused");
  check(fake.made.size() == 2 && fake.made[1].size() == 5 && fake.made[1][0] == 130,
        "and takes the thread reporting the frame first");
  check(logged("refused") == 0, "no final refusal");
}

void test_thread_cap() {
  Fake fake;
  g = &fake;
  fake.self = 130;
  for (int32_t tid = 101; tid <= 145; ++tid) fake.threads.push_back(tid);  // 45 threads, none refused
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({32}), "never more than 32 ids are handed over");
  check(fake.made[0].size() == 32 && fake.made[0][0] == 130 && fake.made[0].back() == 132,
        "over the cap, the preferred threads truncated: the reporter's first, then the host's in order");
  check(logged("takes 32 of the 45 threads") == 1, "one line for the truncated session");
  for (int32_t tid = 146; tid <= 150; ++tid) fake.threads.push_back(tid);
  second(hint);
  second(hint);
  check(fake.sets == 0, "new background workers outside the cap do not renew the session");
  fake.window.push_back(150);
  fake.threads.push_back(151);
  second(hint);
  second(hint);
  check(fake.sets == 1 && fake.set_to[0].size() == 32 && fake.set_to[0][1] == 150,
        "a new window thread enters the capped session");
}

void test_placement_snapshot() {
  Fake fake;
  g = &fake;
  fake.self = 10;
  fake.threads = {10, 11};
  FrameHint hint(seam_say, test_seams(), &fake);
  auto frame = [&] { hint.report(4000000, 8000000, true, true); };
  frame();
  fake.now += 1000000000;
  hint.offer_threads({{12, "worker"}, {10, "reporter"}});
  fake.now += 1100000000;
  frame();
  check(fake.scans == 1 && fake.sets == 0 && fake.reports.size() == 2,
        "resume reports immediately without a stale snapshot or a second scan");
  std::vector<FrameHint::Thread> workers;
  for (int tid = 50; tid >= 10; --tid)
    workers.push_back({tid, tid == 49 ? "reims-vgpu.wind" : "host"});
  hint.offer_threads(workers);
  frame();
  check(fake.scans == 1 && fake.sets == 1 && fake.set_to[0].size() == 32 &&
        fake.set_to[0][0] == 10 && fake.set_to[0][1] == 49 && fake.set_to[0][2] == 11,
        "a placement snapshot supplies the names and sorted IDs while keeping the reporter first");
  hint.offer_threads({{10, "reporter"}});
  frame();
  check(fake.sets == 1, "a new scan does not shorten the two second refresh interval");
  fake.now += 2000000000;
  hint.offer_threads({{10, "reporter"}, {70, "rvg-compile-1"}});
  frame();
  check(fake.scans == 1 && fake.sets == 2 && fake.set_to.back() == std::vector<int32_t>{10},
        "a fresh snapshot retires workers without re-reading proc");
}

void test_refused_then_smaller() {
  Fake fake;
  g = &fake;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  auto seams = test_seams();
  seams.max_threads = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({10, 5}), "10 threads were refused and 5 taken");
  check(fake.made.size() == 2 && fake.made[1] == std::vector<int32_t>({101, 102, 103, 104, 105}),
        "the session's 5 are the first of the set");
  check(logged("was refused") == 0, "a refusal that was recovered from is not a line of its own");
  check(logged("takes 5 of the 10 threads") == 1, "one line for the session that was taken");
}

void test_no_retry_while_threads_stand() {
  Fake fake;
  g = &fake;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  const int creates = fake.creates;
  for (int i = 0; i < 20; ++i) second(hint);
  check(fake.creates == creates && fake.sets == 0, "the session is not asked for again");
  check(logged("takes 5 of the 10 threads") == 1, "and no line is written again");
}

void test_all_refused_is_not_retried() {
  Fake fake;
  g = &fake;
  fake.refuse_above = 0;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({10, 5, 3, 2, 1}), "down to one thread, then nothing");
  for (int i = 0; i < 20; ++i) second(hint);
  check(fake.creates == 5, "no session is asked for again while the threads stand");
  check(logged("was refused") == 1, "one refusal line");
  fake.threads.push_back(111);
  second(hint);
  check(fake.scans == 12 && fake.creates == 5, "a refusal also respects the two-second scan interval");
  second(hint);
  check(fake.creates == 10 && fake.asked.size() == 10 && fake.asked[5] == 11,
        "a changed set asks once more, from its size down");
  check(logged("was refused") == 1, "still one refusal line");
}

// A Galaxy S21 Ultra's service: no HAL, every session refused.
void test_no_hal_is_not_retried() {
  Fake fake;
  g = &fake;
  fake.rate = -1;
  fake.refuse_above = 0;
  for (int32_t tid = 101; tid <= 140; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({32, 16, 8, 4, 2, 1}), "without a HAL, down to one thread once");
  check(logged("has no hint sessions") == 1 && logged("was refused") == 0, "one line naming the HAL");
  fake.threads.push_back(141);
  for (int i = 0; i < 10; ++i) second(hint);
  check(fake.creates == 6 && fake.scans == 2 && fake.reports.empty(),
        "and nothing more: no scan, no session, no report, even when the threads change");
}

// A negative rate alone does not stop a service that takes the session.
void test_no_rate_but_session_taken() {
  Fake fake;
  g = &fake;
  fake.rate = -1;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  auto seams = test_seams();
  seams.max_threads = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({10, 5}) && fake.reports.size() == 1,
        "a negative rate still halves a refusal, and the smaller session is used");
  check(logged("has no hint sessions") == 0, "with no line naming the HAL");
  Fake taken;
  g = &taken;
  taken.rate = -1;
  for (int32_t tid = 101; tid <= 103; ++tid) taken.threads.push_back(tid);
  FrameHint other(seam_say, test_seams(), &taken);
  second(other);
  check(taken.creates == 1 && taken.reports.size() == 1 && logged("has no hint sessions") == 0,
        "a session taken despite a negative rate is used as usual");
}

void test_growth_after_a_session() {
  Fake fake;
  g = &fake;
  fake.cap = 5;
  fake.refuse_above = 5;
  fake.workers = {201, 202, 203, 301};
  fake.threads = {101, 102, 103, 201, 202, 203, 301};
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.made.size() == 1 && fake.made[0] == std::vector<int32_t>({101, 102, 103}),
        "library workers are excluded even when total threads are under the cap");
  fake.threads = {101, 102, 103, 104, 105, 106, 201, 202, 203, 301};
  second(hint);
  second(hint);
  check(fake.creates == 1 && fake.closes == 0, "the session is changed in place");
  check(fake.sets == 2 && fake.set_to[0] == std::vector<int32_t>({101, 102, 103, 104, 105, 106}) &&
            fake.set_to[1] == std::vector<int32_t>({101, 102, 103, 104, 105}),
        "and grows in place with non-library threads while respecting the cap");
  fake.refuse_above = 10;
  fake.threads.push_back(107);
  second(hint);
  second(hint);
  check(fake.sets == 3 &&
            fake.set_to.back() == std::vector<int32_t>({101, 102, 103, 104, 105, 106, 107}),
        "a changed set can grow past the old fallback without adding workers");
}

void test_recreate_without_set_threads() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102, 103, 104, 105, 106};
  fake.cap = 4;
  fake.refuse_above = 2;
  auto seams = test_seams();
  seams.set_threads = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({6, 4, 2}), "keep shrinking if the advertised count also fails");
  fake.threads.push_back(107);
  fake.refuse_above = 7;
  second(hint);
  second(hint);
  check(fake.closes == 1 && fake.sets == 0 && fake.made.back() == fake.threads,
        "without setThreads, recreate with the new full set");
}

void test_frame_threads_prioritized() {
  Fake fake;
  g = &fake;
  fake.self = 950;
  fake.cap = 5;
  fake.refuse_above = 5;
  fake.workers = {901, 902, 903, 904};  // the library's background (compile) threads
  fake.window = {915};                  // reims-vgpu.wind, last in TID order
  fake.frame = {911, 912, 913, 914};    // m2v-submit, m2v-complete, gpu-service, display-link
  fake.vgpu = {50, 51, 52};             // early-TID rvg-control, rvg-queue-, rvg-lane- threads
  fake.threads = {50, 51, 52, 950, 901, 911, 101, 902, 912, 102, 903, 913, 103, 904, 914, 104, 105, 915, 106};
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({15, 5}),
        "a capped hint session excludes kLibrary workers first and falls back to five threads");
  check(fake.made.size() == 2 &&
            fake.made[1] == std::vector<int32_t>({950, 915, 911, 912, 913}),
        "the window thread is taken ahead of core frame threads, and early vGPU threads do not displace kFrame");
}

void test_vgpu_threads_above_host_and_workers() {
  Fake fake;
  g = &fake;
  fake.self = 950;
  fake.cap = 6;
  fake.refuse_above = 6;
  fake.workers = {901, 902};
  fake.window = {915};
  fake.frame = {911, 912};
  fake.vgpu = {801, 802, 803};
  fake.threads = {101, 102, 801, 802, 803, 901, 902, 911, 912, 915, 950};
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.made.size() == 2 &&
            fake.made[1] == std::vector<int32_t>({950, 915, 911, 912, 801, 802}),
        "kVgpu threads sit below kFrame and ahead of host and background library threads");
}

void test_sparse_resume() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  FrameHint hint(seam_say, test_seams(), &fake);
  auto frame = [&](int gap_ms, int work_ms = 3) {
    fake.now += gap_ms * 1000000LL;
    hint.report(work_ms * 1000000LL, 8000000);
  };
  frame(0);
  for (int gap : {82, 115, 99, 99, 82}) frame(gap);
  check(fake.workload_increases.empty() && fake.reports.back() == 3000000,
        "idle Home Screen updates keep their measured duration");
  frame(33);
  check(fake.workload_increases.size() == 1 && fake.reports.back() == 12000000,
        "the first animation frame after sparse updates gets the resume hint");
  frame(16);
  frame(8);
  check(fake.workload_increases.size() == 1 && fake.reports.back() == 3000000,
        "ongoing animation does not repeat the hint");
  for (int i = 0; i < 4; ++i) frame(90, 80);
  frame(16);
  check(fake.workload_increases.size() == 1, "expensive frames do not count as idle time");
  frame(100);
  frame(100);
  frame(16);
  check(fake.workload_increases.size() == 1, "a short slowdown does not count as idle");
  for (int i = 0; i < 4; ++i) frame(100);
  frame(300);
  frame(16);
  check(fake.workload_increases.size() == 2, "a full idle gap consumes the sparse run");
}

void test_workload_increase_on_idle_resume() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(4000000, 8000000);
  fake.now += 250000000;
  hint.report(4000000, 8000000);
  check(fake.workload_increases.empty(), "no workload increase notification at or under idle gap threshold");
  fake.now += 250000001;
  hint.report(3000000, 8000000);
  check(fake.workload_increases.size() == 1 && fake.workload_increases[0].cpu &&
            fake.workload_increases[0].gpu,
        "idle resume notifies CPU and GPU workload increase");
  fake.now += 10000000;
  hint.report(3000000, 8000000);
  check(fake.workload_increases.size() == 1, "active follow-up frames do not repeat workload increase");

  Fake legacy;
  g = &legacy;
  legacy.threads = {101, 102};
  auto seams = test_seams();
  seams.notify_workload_increase = nullptr;
  FrameHint legacy_hint(seam_say, seams, &legacy);
  legacy_hint.report(4000000, 8000000);
  legacy.now += 250000001;
  legacy_hint.report(3000000, 8000000);
  check(legacy.reports == std::vector<int64_t>({4000000, 12000000}),
        "without API 36 workload increase, idle resume still keeps boosted duration fallback");
}

// Exercise the real /proc name reader. An ordinary host thread precedes the
// decoder helper in the list, but only one slot is left after the reporting thread.
void test_decoder_name() {
  Fake fake;
  g = &fake;
  const auto decoder = static_cast<int32_t>(syscall(SYS_gettid));
  fake.self = 10000001;
  fake.threads = {fake.self, 10000002, decoder};
  fake.refuse_above = 2;
  auto seams = test_seams();
  seams.thread_kind = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  char saved[16] = {};
  pthread_getname_np(pthread_self(), saved, sizeof saved);
  pthread_setname_np(pthread_self(), "rvg-helper");
  second(hint);
  pthread_setname_np(pthread_self(), saved);
  check(fake.made.size() == 2 && fake.made.back() == std::vector<int32_t>({fake.self, decoder}),
        "a command buffer decoder helper precedes ordinary host threads");
}

void test_timeout_samples() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  fake.now = 5000000000;
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(5000000, 8000000);
  fake.now += 50000000;
  hint.report(50000000, 8000000, false);
  check(fake.reports == std::vector<int64_t>({5000000, 50000000}),
        "a timed-out present still reports its elapsed time to the hint service");
  fake.now += 950000000;
  hint.report(6000000, 8000000);
  check(logged("2 frames in") == 1 && logged("longest 6.0") == 1 && logged("longest 50.0") == 0,
        "only confirmed draws enter swap-to-picture median and longest times");
  check(logged("1 presents timed out") == 1,
        "timed-out presents are counted separately");

  Fake only_timeouts;
  g = &only_timeouts;
  only_timeouts.threads = {101};
  only_timeouts.now = 1000000000;
  FrameHint timeout_hint(seam_say, test_seams(), &only_timeouts);
  timeout_hint.report(50000000, 8000000, false);
  only_timeouts.now += 1000000000;
  timeout_hint.report(50000000, 8000000, false);
  check(only_timeouts.reports.size() == 2 && logged("0 frames drawn") == 1 &&
            logged("2 presents timed out") == 1,
        "a second of only timeouts logs them without a swap-to-picture sample");
}

void test_library_threads_excluded_at_all_counts() {
  // <= 32 total threads: kLibrary workers never enter the session, and worker churn does not call setThreads.
  {
    Fake fake;
    g = &fake;
    fake.window = {101};
    fake.frame = {102, 103};
    fake.vgpu = {104};
    fake.workers = {201, 202, 203, 204};
    fake.threads = {101, 102, 103, 104, 201, 202, 203};
    FrameHint hint(seam_say, test_seams(), &fake);
    second(hint);
    check(fake.made.size() == 1 && fake.made[0] == std::vector<int32_t>({101, 102, 103, 104}),
          "kLibrary workers are excluded when total threads <= 32");
    fake.threads.push_back(204);
    second(hint);
    second(hint);
    check(fake.sets == 0, "spawning a kLibrary worker does not churn the ADPF session");
  }
  // > 32 total threads: kLibrary workers are excluded and 32-thread ceiling is preserved.
  {
    Fake fake;
    g = &fake;
    fake.self = 500;
    for (int32_t tid = 101; tid <= 135; ++tid) fake.threads.push_back(tid);
    for (int32_t tid = 201; tid <= 208; ++tid) {
      fake.workers.push_back(tid);
      fake.threads.push_back(tid);
    }
    fake.threads.push_back(500);
    FrameHint hint(seam_say, test_seams(), &fake);
    second(hint);
    bool has_worker = false;
    if (!fake.made.empty()) {
      for (int32_t tid : fake.made[0])
        if (tid >= 201 && tid <= 208) has_worker = true;
    }
    check(fake.made.size() == 1 && fake.made[0].size() == 32 && !has_worker,
          "over 32 threads, session preserves the 32-thread cap and excludes all kLibrary workers");
  }
}

void test_live_tid_retry_on_transient_exit() {
  // On create: a transient exited TID causes EINVAL, live refresh drops it and succeeds without shrinking.
  {
    Fake fake;
    g = &fake;
    fake.cap = 5;
    fake.refuse_tid = 999;
    fake.drop_refused_tid_on_next_scan = true;
    fake.threads = {101, 102, 103, 104, 105, 106, 107, 108, 109, 999};
    FrameHint hint(seam_say, test_seams(), &fake);
    second(hint);
    check(fake.asked == std::vector<size_t>({10, 9}),
          "transient exited TID triggers one live-TID refresh and retries without shrinking");
    check(fake.made.size() == 2 &&
              fake.made[1] == std::vector<int32_t>({101, 102, 103, 104, 105, 106, 107, 108, 109}),
          "retried session keeps all nine live threads");
    check(logged("was refused") == 0, "recovered transient-TID refusal is not logged as a refusal");
  }
  // On setThreads: same recovery without shrinking an existing session.
  {
    Fake fake;
    g = &fake;
    fake.cap = 5;
    fake.threads = {101, 102, 103, 104, 105, 106};
    FrameHint hint(seam_say, test_seams(), &fake);
    second(hint);
    fake.refuse_tid = 888;
    fake.drop_refused_tid_on_next_scan = true;
    fake.threads = {101, 102, 103, 104, 105, 106, 107, 888};
    second(hint);
    second(hint);
    check(fake.sets == 2 &&
              fake.set_to.back() == std::vector<int32_t>({101, 102, 103, 104, 105, 106, 107}),
          "setThreads failure from a transient exited TID recovers via live-TID retry without shrinking");
  }
}

void test_concurrent_rename_during_adpf_selection() {
  static int calls = 0;
  calls = 0;
  Fake fake;
  g = &fake;
  // 33 threads initially qualify (> kMaxSessionThreads = 32), triggering preferred() ranking.
  // If thread_kind were called twice, threads 1001..1005 would flip to kLibrary on the second pass
  // and shrink ranked below 32. Single-pass classification keeps 32 valid entries.
  for (int i = 0; i < 33; ++i) fake.threads.push_back(1000 + i);
  auto seams = test_seams();
  seams.thread_kind = [](int32_t tid) {
    ++calls;
    if (calls > 33 && tid >= 1001 && tid <= 1005) return FrameHint::ThreadKind::kLibrary;
    return FrameHint::ThreadKind::kHost;
  };
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(calls == 33, "thread_kind is queried once per thread per scan");
  check(fake.asked.size() == 1 && fake.asked[0] == 32 && fake.made[0].size() == 32,
        "ADPF session count matches ranked threads with no out-of-bounds read");
}

void test_guest_session() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  fake.guests = {{500, "SpringBoard"}, {501, "backboardd"}};
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.add_guest(500);
  hint.add_guest(501);
  hint.add_guest(777);  // no such thread
  hint.report(5000000, 8000000);
  check(fake.made.size() == 2 && fake.made[0] == std::vector<int32_t>({101, 102}) &&
            fake.made[1] == std::vector<int32_t>({500, 501}),
        "iOS's threads get a session of their own beside the host's");
  check(fake.reports == std::vector<int64_t>({5000000, 5000000}), "each frame is reported to both sessions");
  check(fake.targets == std::vector<int64_t>({6000000, 6000000}), "both sessions take the frame's target");

  fake.guests.erase(500);
  fake.now += 1000000000;
  hint.report(5000000, 8000000);
  check(fake.sets == 0, "a guest thread's end waits for the two-second scan");
  fake.now += 1000000000;
  hint.report(5000000, 8000000);
  check(fake.set_to.size() == 1 && fake.set_to[0] == std::vector<int32_t>({501}),
        "a guest thread that ended leaves the session");

  fake.guests[501] = "SpringBoard";  // the id is another thread's now
  fake.guests[502] = "MobileSafari";
  hint.add_guest(502);
  fake.now += 10000000;
  hint.report(5000000, 8000000);
  check(fake.set_to.size() == 2 && fake.set_to[1] == std::vector<int32_t>({502}),
        "a newly named thread joins at once, a renamed id leaves");

  fake.guests.clear();
  fake.now += 2000000000;
  hint.report(5000000, 8000000);
  check(fake.closes == 1, "with none of iOS's threads left, its session closes");
}

// Where placement scans bring this process's threads, those wait, once due, for the scan's
// snapshot, frame after frame. iOS's threads keep their own two-second clock all the same: one
// that ended still leaves the guest's session, and their names are not read at every frame.
void test_guest_with_placement_scans() {
  Fake fake;
  g = &fake;
  fake.self = 10;
  fake.threads = {10, 11};
  fake.guests = {{500, "SpringBoard"}, {501, "backboardd"}};
  FrameHint hint(seam_say, test_seams(), &fake);
  auto frame = [&] { hint.report(4000000, 8000000, true, true); };
  hint.add_guest(500);
  hint.add_guest(501);
  frame();
  check(fake.scans == 1 && fake.made.size() == 2 && fake.made[1] == std::vector<int32_t>({500, 501}),
        "with placement scans iOS's threads get their session at the first frame");
  const int reads = fake.guest_reads;
  fake.guests.erase(500);
  fake.now += 2100000000;
  for (int i = 0; i < 10; ++i) {
    frame();
    fake.now += 8000000;
  }
  check(fake.scans == 1 && fake.sets == 1, "this process's threads wait for a placement scan");
  check(fake.set_to.size() == 1 && fake.set_to[0] == std::vector<int32_t>({501}),
        "a guest thread that ended leaves the session with no placement scan");
  check(fake.guest_reads - reads == 2, "iOS's threads are read once in two seconds, not at every frame");
}

void test_guest_resume_and_refusal() {
  Fake fake;
  g = &fake;
  fake.threads = {101};
  fake.guests = {{500, "a"}, {501, "b"}, {502, "c"}, {503, "d"}};
  fake.refuse_above = 1;
  FrameHint hint(seam_say, test_seams(), &fake);
  for (int32_t tid : {500, 501, 502, 503}) hint.add_guest(tid);
  hint.report(5000000, 8000000);
  check(fake.made.size() == 4 && fake.made[3] == std::vector<int32_t>({503}),
        "a refused guest session is tried with the latest named half, down to one");
  fake.now += 300000000;
  hint.report(5000000, 8000000);
  check(fake.workload_increases.size() == 2, "idle resume notifies both sessions");
}

// A session the service holds to fewer threads than iOS named still follows them: the thread it
// has ends, another is named.
void test_guest_capped_session_follows() {
  Fake fake;
  g = &fake;
  fake.threads = {101};
  fake.guests = {{500, "a"}, {501, "b"}, {502, "c"}, {503, "d"}};
  fake.refuse_above = 1;
  FrameHint hint(seam_say, test_seams(), &fake);
  for (int32_t tid : {500, 501, 502, 503}) hint.add_guest(tid);
  hint.report(5000000, 8000000);
  check(logged("a session of 1 of iOS's 4 threads") == 1, "the log tells a session of part of iOS's threads");

  fake.guests.erase(503);
  fake.now += 2000000000;
  hint.report(5000000, 8000000);
  check(fake.set_to.size() == 3 && fake.set_to[0].size() == 3 && fake.set_to[1].size() == 2 &&
            fake.set_to[2] == std::vector<int32_t>({502}),
        "when the capped session's thread ends, a refused change is tried smaller, down to one that stands");

  fake.guests[504] = "e";
  hint.add_guest(504);
  fake.now += 10000000;
  hint.report(5000000, 8000000);
  check(fake.set_to.back() == std::vector<int32_t>({504}), "a newly named thread takes the capped session's place");

  // Without setThreads (API 33) the new session is made before the old one is closed.
  Fake old;
  g = &old;
  old.threads = {101};
  old.guests = {{500, "a"}, {501, "b"}};
  old.refuse_above = 1;
  auto seams = test_seams();
  seams.set_threads = nullptr;
  FrameHint recreated(seam_say, seams, &old);
  for (int32_t tid : {500, 501}) recreated.add_guest(tid);
  recreated.report(5000000, 8000000);
  check(old.made.back() == std::vector<int32_t>({501}) && old.closes == 0, "a capped session without setThreads");
  old.guests.erase(501);
  old.now += 2000000000;
  recreated.report(5000000, 8000000);
  check(old.made.back() == std::vector<int32_t>({500}) && old.closes == 1,
        "without setThreads a thread that stands takes the ended one's place in a new session");

  // A thread the capped session left out, named the compositor's after a frame was reported:
  // the same threads stand, in another rank, and the session is the compositor's.
  for (bool set_threads : {true, false}) {
    Fake late;
    g = &late;
    late.threads = {101};
    late.guests = {{600, "WindowServer"}, {601, "a"}};
    late.refuse_above = 1;
    auto late_seams = test_seams();
    if (!set_threads) late_seams.set_threads = nullptr;
    FrameHint promoted(seam_say, late_seams, &late);
    promoted.add_guest(600);
    promoted.add_guest(601);
    promoted.report(5000000, 8000000);
    check(late.made.back() == std::vector<int32_t>({601}), "of two apps under a limit of one, the one named last has the session");
    promoted.add_guest(600, true);
    late.now += 10000000;
    promoted.report(5000000, 8000000);
    check(set_threads ? !late.set_to.empty() && late.set_to.back() == std::vector<int32_t>({600})
                      : late.made.back() == std::vector<int32_t>({600}) && late.closes == 1,
          set_threads ? "an app's thread named the compositor's after a frame takes the capped session"
                      : "as it does in a new session where there is no setThreads");
    const int creates = late.creates, sets = late.sets, closes = late.closes;
    promoted.add_guest(600, true);
    promoted.add_guest(600);
    promoted.add_guest(601);
    for (int i = 0; i < 3; ++i) {
      late.now += 2000000000;
      promoted.report(5000000, 8000000);
    }
    check(late.creates == creates && late.sets == sets && late.closes == closes,
          "and nothing is asked for when they are named again as what they are");
  }

  // Where the session takes them all, a thread named the compositor's changes nothing to ask for.
  Fake all;
  g = &all;
  all.threads = {101};
  all.guests = {{600, "WindowServer"}, {601, "a"}};
  FrameHint whole(seam_say, test_seams(), &all);
  whole.add_guest(600);
  whole.add_guest(601);
  whole.report(5000000, 8000000);
  const int creates = all.creates, sets = all.sets;
  whole.add_guest(600, true);
  all.now += 10000000;
  whole.report(5000000, 8000000);
  check(all.creates == creates && all.sets == sets && all.closes == 0,
        "a session of all of iOS's threads is not asked for again when one is named the compositor's");
}

// What the service made of iOS's threads is not asked again while the same threads stand.
void test_guest_no_retry_while_threads_stand() {
  for (bool set_threads : {true, false}) {
    Fake fake;
    g = &fake;
    fake.threads = {101};
    fake.guests = {{500, "a"}, {501, "b"}, {502, "c"}, {503, "d"}};
    fake.refuse_above = 1;
    auto seams = test_seams();
    if (!set_threads) seams.set_threads = nullptr;
    FrameHint hint(seam_say, seams, &fake);
    for (int32_t tid : {500, 501, 502, 503}) hint.add_guest(tid);
    hint.report(5000000, 8000000);
    const int creates = fake.creates, sets = fake.sets, closes = fake.closes;
    for (int i = 0; i < 3; ++i) {
      fake.now += 2000000000;
      hint.report(5000000, 8000000);
    }
    check(fake.creates == creates && fake.sets == sets && fake.closes == closes,
          set_threads ? "a session of part of iOS's threads is not asked for again while they stand"
                      : "nor closed and made again where there is no setThreads");
  }

  Fake fake;
  g = &fake;
  fake.threads = {101};
  fake.guests = {{500, "a"}, {501, "b"}, {502, "c"}};
  fake.refuse_guests = true;
  FrameHint hint(seam_say, test_seams(), &fake);
  for (int32_t tid : {500, 501, 502}) hint.add_guest(tid);
  hint.report(5000000, 8000000);
  check(fake.asked == std::vector<size_t>({1, 3, 2, 1}), "a refused session of iOS's threads is tried down to one");
  for (int i = 0; i < 3; ++i) {
    fake.now += 2000000000;
    hint.report(5000000, 8000000);
  }
  check(fake.creates == 4 && logged("iOS's 3 threads were refused") == 1,
        "a session of iOS's threads refused down to one is not asked for again while they stand");
  hint.add_guest(501);  // named again: the same threads still
  fake.now += 10000000;
  hint.report(5000000, 8000000);
  check(fake.creates == 4, "nor when one of them is named again");
  fake.guests[503] = "d";
  hint.add_guest(503);
  fake.now += 10000000;
  hint.report(5000000, 8000000);
  check(fake.creates == 7 && logged("were refused") == 1, "it is asked for again once another is named");
  fake.refuse_guests = false;
  fake.guests.erase(500);
  fake.now += 2000000000;
  hint.report(5000000, 8000000);
  check(fake.made.back() == std::vector<int32_t>({501, 502, 503}), "and when one ends");
}

// The thread that gives the compositor's swaps is named once: it keeps its place however many
// apps are named after it.
void test_guest_compositor_stays() {
  Fake fake;
  g = &fake;
  fake.threads = {101};
  fake.guests[400] = "backboardd";
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.add_guest(400, true);
  for (int32_t tid = 500; tid < 540; ++tid) {
    fake.guests[tid] = "app";
    hint.add_guest(tid);
  }
  hint.report(5000000, 8000000);
  std::vector<int32_t> want = {400};
  for (int32_t tid = 509; tid < 540; ++tid) want.push_back(tid);
  check(fake.made.size() == 2 && fake.made[1] == want,
        "of more than 32 named, the session is the compositor's thread and the 31 apps named last");

  for (int32_t tid = 515; tid < 540; ++tid) fake.guests.erase(tid);
  fake.now += 2000000000;
  hint.report(5000000, 8000000);
  want = {400};
  for (int32_t tid = 500; tid < 515; ++tid) want.push_back(tid);
  check(fake.set_to.size() == 1 && fake.set_to[0] == want,
        "as apps end, those named before them have their place again beside the compositor's");

  // Far more named than are kept: those that are gone are forgotten first, then the apps named
  // longest ago, and never the compositor's.
  for (int32_t tid = 1000; tid < 1400; ++tid) {
    fake.guests[tid] = "app";
    hint.add_guest(tid);
    if (tid < 1390) fake.guests.erase(tid);
  }
  for (int32_t tid = 500; tid < 510; ++tid) fake.guests.erase(tid);
  fake.now += 2000000000;
  hint.report(5000000, 8000000);
  want = {400, 510, 511, 512, 513, 514};
  for (int32_t tid = 1390; tid < 1400; ++tid) want.push_back(tid);
  check(fake.set_to.back() == want, "named threads that ended make room for the ones that stand");
  for (int32_t tid = 2000; tid < 2400; ++tid) {
    fake.guests[tid] = "app";
    hint.add_guest(tid);
  }
  for (int32_t tid = 2000; tid < 2400; ++tid) fake.guests.erase(tid);
  fake.now += 2000000000;
  hint.report(5000000, 8000000);
  check(fake.set_to.back() == std::vector<int32_t>({400}),
        "the compositor's thread is still there after hundreds of apps were named and ended");

  // An app's thread named again as the compositor's is the compositor's from then on.
  Fake both;
  g = &both;
  both.threads = {101};
  both.guests = {{600, "WindowServer"}, {601, "a"}, {602, "b"}};
  both.refuse_above = 1;
  FrameHint second_hint(seam_say, test_seams(), &both);
  second_hint.add_guest(600);
  second_hint.add_guest(600, true);
  second_hint.add_guest(600);
  second_hint.add_guest(601);
  second_hint.add_guest(602);
  second_hint.report(5000000, 8000000);
  check(both.made.back() == std::vector<int32_t>({600}), "under a limit the compositor's thread comes before the apps'");
}

void test_driver_and_display_reader_classification() {
  for (const char* comm :
       {"mali-event-hand", "mali-event-hand\n", "ImageReader-117", "ImageReader-117\n"}) {
    check(FrameHint::classify_comm(comm) == FrameHint::ThreadKind::kVgpu, comm);
  }
  for (const char* comm : {"rvg-event-waits", "rvg-event-waits\n", "rvg-compile-0"}) {
    check(FrameHint::classify_comm(comm) == FrameHint::ThreadKind::kLibrary, comm);
  }
  for (const char* comm :
       {"ImageReader", "mali-event", "mali-utility-wo", "mali-mem-purge", "mali-cmar-backe"}) {
    check(FrameHint::classify_comm(comm) == FrameHint::ThreadKind::kHost, comm);
  }

  // On capped devices (e.g. OnePlus CPH2651), ImageReader-* and mali-event-hand spawn before
  // m2v-submit, m2v-complete, gpu-service, and display-link. Keeping them in kVgpu prevents early
  // TIDs from evicting any of the four kFrame threads while still ranking them ahead of kHost when
  // slots allow, and rvg-event-waits stays excluded in kLibrary.
  static const std::vector<FrameHint::Thread>* comm_table = nullptr;
  const std::vector<FrameHint::Thread> entries = {
      {101, "gpu-host"},
      {102, "Binder:gpu_1"},
      {110, "ImageReader-117"},
      {115, "mali-event-hand"},
      {120, "rvg-event-waits"},
      {125, "rvg-compile-0"},
      {500, "m2v-submit"},
      {501, "m2v-complete"},
      {502, "gpu-service"},
      {503, "display-link"},
      {600, "reims-vgpu.wind"},
      {950, "reporter"},
  };
  comm_table = &entries;
  auto comm_seams = [] {
    auto seams = test_seams();
    seams.thread_kind = [](int32_t tid) {
      for (const FrameHint::Thread& entry : *comm_table)
        if (entry.tid == tid) return FrameHint::classify_comm(entry.comm.c_str());
      return FrameHint::ThreadKind::kHost;
    };
    return seams;
  };

  {
    Fake fake;
    g = &fake;
    fake.self = 950;
    fake.cap = 5;
    fake.refuse_above = 5;
    for (const FrameHint::Thread& entry : entries) fake.threads.push_back(entry.tid);
    FrameHint hint(seam_say, comm_seams(), &fake);
    second(hint);
    check(fake.asked == std::vector<size_t>({10, 5}),
          "5-cap session excludes rvg-event-waits and rvg-compile-0 first and falls back to five");
    check(fake.made.size() == 2 &&
              fake.made[1] == std::vector<int32_t>({950, 600, 500, 501, 502}),
          "under cap 5, early-TID ImageReader-117 and mali-event-hand stay behind m2v-submit, m2v-complete, and gpu-service");
  }

  {
    Fake fake;
    g = &fake;
    fake.self = 950;
    fake.cap = 6;
    fake.refuse_above = 6;
    for (const FrameHint::Thread& entry : entries) fake.threads.push_back(entry.tid);
    FrameHint hint(seam_say, comm_seams(), &fake);
    second(hint);
    check(fake.asked == std::vector<size_t>({10, 6}),
          "6-cap session excludes kLibrary threads first and falls back to six");
    check(fake.made.size() == 2 &&
              fake.made[1] == std::vector<int32_t>({950, 600, 500, 501, 502, 503}),
          "under cap 6, all four kFrame threads (m2v-submit, m2v-complete, gpu-service, display-link) stay ahead of ImageReader-117 and mali-event-hand");
  }

  {
    Fake fake;
    g = &fake;
    fake.self = 950;
    fake.cap = 8;
    fake.refuse_above = 8;
    for (const FrameHint::Thread& entry : entries) fake.threads.push_back(entry.tid);
    FrameHint hint(seam_say, comm_seams(), &fake);
    second(hint);
    check(fake.made.size() == 2 &&
              fake.made[1] == std::vector<int32_t>({950, 600, 500, 501, 502, 503, 110, 115}),
          "with slots past kFrame, ImageReader-117 and mali-event-hand outrank earlier kHost threads while rvg-event-waits remains excluded");
  }
}

}  // namespace

// A HAL with no sessions is asked for none over iOS's threads either.
void test_no_hal_no_guest_session() {
  Fake fake;
  g = &fake;
  fake.rate = -1;
  fake.refuse_above = 0;
  fake.threads = {101};
  fake.guests = {{500, "SpringBoard"}};
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.add_guest(500);
  second(hint);
  second(hint);
  check(fake.asked == std::vector<size_t>({1}) && logged("iOS's") == 0,
        "without a HAL, no session of iOS's threads is asked for");
}

int main() {
  test_frame_policy();
  test_timeout_samples();
  test_thread_cap();
  test_reporter_moves();
  test_reporter_after_worker_rename();
  test_placement_snapshot();
  test_cap_after_refusal();
  test_refused_then_smaller();
  test_no_retry_while_threads_stand();
  test_all_refused_is_not_retried();
  test_no_hal_is_not_retried();
  test_no_rate_but_session_taken();
  test_growth_after_a_session();
  test_recreate_without_set_threads();
  test_frame_threads_prioritized();
  test_workload_increase_on_idle_resume();
  test_sparse_resume();
  test_vgpu_threads_above_host_and_workers();
  test_decoder_name();
  test_library_threads_excluded_at_all_counts();
  test_live_tid_retry_on_transient_exit();
  test_concurrent_rename_during_adpf_selection();
  test_guest_session();
  test_guest_with_placement_scans();
  test_guest_resume_and_refusal();
  test_guest_capped_session_follows();
  test_guest_no_retry_while_threads_stand();
  test_guest_compositor_stays();
  test_no_hal_no_guest_session();
  test_driver_and_display_reader_classification();
  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
