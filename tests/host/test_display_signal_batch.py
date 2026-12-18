#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Actions-only regression of the real display drain, import, wait and swap.

The device/ring and peer watcher are fixtures, not a GPU benchmark. Compile the
production methods with the pinned wire headers and real DisplayEvents/run_swap.
Count lock/notification work separately from concurrent dependency tests.
"""

from pathlib import Path
import os
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / 'gpu/host/gpu-host.cpp').read_text()
OUT = ROOT / 'build/gpu-host-qa/display-signals'


def function(source, signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


PREAMBLE = r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "reims_graphics_wire.h"
#include "RgfxSharedEventPorts.hpp"
#include "gpu/host/display_events.hpp"
#include "kernel/gpu_link.h"
using idroid::DisplayEvents;
using idroid::EventPort;
namespace gpulink = idroid::gpulink;
using namespace std::chrono_literals;
constexpr int32_t kIOReturnSuccess = 0, kIOReturnAborted = -1,
                  kIOReturnTimeout = -2, kIOReturnNotReady = -3;
constexpr uint64_t kDisplayRing = 0x4000, kRingAt = 64,
                   kProducer = offsetof(RgfxRingHeader, producer),
                   kConsumer = offsetof(RgfxRingHeader, consumer),
                   kArmed = offsetof(RgfxRingHeader, armed);
bool g_early_frame_hint = false, g_frame_hint = false;
#define VERBOSE(...) ((void)0)
template<class... Args> void say(const char*, Args...) {}
struct PeerWatcher { struct Watch { std::atomic<bool> gone{false}, fallback{false}; }; };
bool peer_gone(int) { return false; }
struct CountedMutex {
  std::mutex mutex;
  std::atomic<unsigned> locks{0};
  void lock() { mutex.lock(); ++locks; }
  void unlock() { mutex.unlock(); }
};
struct CountedCv {
  std::condition_variable_any cv;
  std::mutex gate;
  std::condition_variable entered;
  unsigned waits = 0;
  std::atomic<unsigned> notices{0};
  void notify_all() { ++notices; cv.notify_all(); }
  template<class Time> void wait_until(std::unique_lock<CountedMutex>& lock, Time end) {
    { std::lock_guard<std::mutex> hold(gate); ++waits; entered.notify_all(); }
    cv.wait_until(lock, end);
  }
  void await(unsigned n) {
    std::unique_lock<std::mutex> hold(gate);
    assert(entered.wait_for(hold, 3s, [&] { return waits >= n; }) && "waiter must enter real display_wait");
  }
};
std::function<void(volatile uint8_t*, uint64_t)> consumer_hook;
std::function<void()> arm_hook;
uint64_t load64(volatile uint8_t* p) {
  return __atomic_load_n(reinterpret_cast<volatile uint64_t*>(p), __ATOMIC_SEQ_CST);
}
void store64(volatile uint8_t* p, uint64_t n) {
  __atomic_store_n(reinterpret_cast<volatile uint64_t*>(p), n, __ATOMIC_SEQ_CST);
  if (consumer_hook) consumer_hook(p, n);
}
void store32(volatile uint8_t* p, uint32_t n) {
  __atomic_store_n(reinterpret_cast<volatile uint32_t*>(p), n, __ATOMIC_SEQ_CST);
  if (arm_hook) { auto hook = std::exchange(arm_hook, {}); hook(); }
}
struct Bytes { const void* data; size_t size; };
template<class T> Bytes bytes_of(const T& t) { return {&t, sizeof t}; }
'''

HOST = r'''
class Host {
 public:
  CountedMutex lock_, display_lock_;
  CountedCv events_changed_;
  DisplayEvents display_events_;
  std::map<uint64_t, EventPort> events_;
  std::vector<uint8_t> memory = std::vector<uint8_t>(kRingAt + RGFX_RING_HEADER_SIZE + kDisplayRing);
  uint8_t* region_ = memory.data();
  std::atomic<uint64_t> display_complete_{kRingAt};
  uint64_t display_consumed_ = 0, produced = 0, display_ids_ = 100;
  uint32_t display_context_ = 2;
  uint64_t display_queue_ = 7;
  bool start_ok = true;
  uint32_t import_status = RGFX_STATUS_OK;
  uint64_t import_value = 0;
  std::function<void()> import_hook;
  struct Output { bool showing(bool) { return true; } } output, *display_out_ = &output;
  struct Hint { template<class F> void before_wait(F f) { (void)f(); } } frame_hint_;
  bool display_start() { return start_ok; }
  void post(Bytes, uint32_t expected = 0, std::vector<uint8_t>* reply = nullptr) {
    if (!expected) return;
    assert(expected == RGFX_EVT_SHARED_EVENT_VALUE && reply);
    if (import_hook) import_hook();
    RgfxSharedEventValue answer = {};
    answer.status = import_status; answer.value = import_value;
    const auto* bytes = reinterpret_cast<const uint8_t*>(&answer);
    reply->assign(bytes, bytes + sizeof answer);
  }
  uint8_t* ring() { return region_ + kRingAt; }
  void ready(uint64_t name, uint64_t object, uint64_t value = 0) {
    EventPort& port = events_[name]; port.exported = true;
    display_events_.link(port, object); port.imported(value);
  }
  void signal(uint64_t object, uint64_t value) {
    const auto left = kDisplayRing - produced % kDisplayRing;
    if (left < sizeof(RgfxEventSignalled)) {
      uint32_t pad[2] = {0, static_cast<uint32_t>(left)};
      memcpy(ring() + RGFX_RING_HEADER_SIZE + produced % kDisplayRing, pad, sizeof pad);
      produced += left;
    }
    RgfxEventSignalled event = {};
    event.header.type = RGFX_EVT_EVENT_SIGNALLED; event.header.size = sizeof event;
    event.obj_id = object; event.value = value;
    memcpy(ring() + RGFX_RING_HEADER_SIZE + produced % kDisplayRing, &event, sizeof event);
    produced += sizeof event;
    store64(ring() + kProducer, produced);
  }
'''

TESTS = r'''
void work(bool require_batch) {
  Host h; h.ready(1, 101); h.ready(2, 202);
  for (unsigned i = 1; i <= 129; ++i) h.signal(i % 2 ? 101 : 202, i);
  h.lock_.locks = 0; h.events_changed_.notices = 0;
  h.take_display_ring();
  assert(h.events_.at(1).value == 129 && h.events_.at(2).value == 128);
  assert(h.display_consumed_ == h.produced);
  printf("signals=129, lock acquisitions=%u, broadcasts=%u\n",
         h.lock_.locks.load(), h.events_changed_.notices.load()); fflush(stdout);
  if (require_batch)
    assert(h.lock_.locks <= 3 && h.events_changed_.notices <= 3 && "one lock and wake per bounded snapshot");
}
void protocol() {
  {
    Host h; h.display_complete_ = 0; h.take_display_ring();
    assert(h.lock_.locks == 0 && h.events_changed_.notices == 0);
  }
  {
    Host h; h.ready(1, 101, 9);
    h.signal(0, 99); h.signal(999, 99); h.signal(101, 8); h.signal(101, 9);
    h.take_display_ring();
    assert(h.events_.at(1).value == 9 && h.events_changed_.notices == 0);
    h.signal(101, 10); h.take_display_ring();
    assert(h.events_.at(1).value == 10 && h.events_changed_.notices == 1 && "tail snapshot must advance and notify");
  }
  {
    Host h; h.ready(1, 101); h.display_consumed_ = h.produced = kDisplayRing - 8;
    store64(h.ring() + kConsumer, h.display_consumed_);
    h.signal(101, 7); h.take_display_ring();
    assert(h.events_.at(1).value == 7 && h.display_consumed_ == h.produced);
  }
  {
    Host h; h.ready(1, 101); h.signal(101, 2);
    arm_hook = [&] {
      assert(h.events_.at(1).value == 2 && h.events_changed_.notices == 1 && "flush before arming the IRQ");
      h.signal(101, 3);
    };
    h.take_display_ring();
    assert(h.events_.at(1).value == 3 && h.display_consumed_ == h.produced && "arm/recheck must not lose a producer");
  }
}
void reuse() {
  Host h; h.ready(1, 101); h.signal(101, 73);
  consumer_hook = [&](volatile uint8_t* at, uint64_t) {
    if (at == h.ring() + kConsumer)
      memset(h.ring() + RGFX_RING_HEADER_SIZE, 0, sizeof(RgfxEventSignalled));
  };
  h.take_display_ring(); consumer_hook = {};
  assert(h.events_.at(1).value == 73 && "snapshot must precede consumer publication");
}
void broken() {
  Host h; h.ready(1, 101); h.signal(101, 7);
  const uint64_t valid = h.produced;
  const uint32_t bad[2] = {RGFX_EVT_EVENT_SIGNALLED, 7};
  memcpy(h.ring() + RGFX_RING_HEADER_SIZE + h.produced, bad, sizeof bad);
  store64(h.ring() + kProducer, h.produced + sizeof bad);
  h.take_display_ring();
  assert(h.events_.at(1).value == 7 && h.events_changed_.notices == 1 && "valid prefix must survive a broken record");
  assert(h.display_complete_ == 0 && h.display_consumed_ == valid);
}
void imports() {
  Host h; h.events_[1].exported = true; h.import_value = 3;
  uint64_t first = 0;
  h.import_hook = [&] {
    first = h.events_.at(1).display_obj;
    assert(first && !h.events_.at(1).display_ready);
    h.signal(first, 12); h.take_display_ring();
  };
  const auto imported = h.display_event(1);
  assert(imported == first && h.events_.at(1).value == 12);
  h.event_unname(1); assert(!h.events_.count(1));
  h.events_[1].exported = true; h.import_status = RGFX_STATUS_REFUSED;
  assert(h.display_event(1) == 0);
  const auto refused = first;
  assert(!h.events_.at(1).display_obj && !h.events_.at(1).display_ready);
  h.import_hook = {}; h.import_status = RGFX_STATUS_OK;
  const auto retry = h.display_event(1);
  assert(retry && retry != refused);
  h.signal(refused, 999); h.signal(retry, 15); h.take_display_ring();
  assert(h.events_.at(1).value == 15 && "failed/unlinked objects must not affect a reused name");
}
gpulink::SwapResult swap(Host& h, PeerWatcher::Watch& peer, uint64_t name,
                        uint64_t target, std::string& calls) {
  return gpulink::run_swap(
      [&] { uint64_t now = 0;
        return h.display_wait(-1, &peer, name, target, 1500, &now) == kIOReturnSuccess; },
      [&](uint64_t* copied) { calls += 'p'; *copied = 1; return true; },
      [&] { calls += 'r'; return true; });
}
void swaps() {
  Host h; h.ready(1, 101); h.ready(2, 202); PeerWatcher::Watch peer;
  std::string a, b;
  auto one = std::async(std::launch::async, [&] { return swap(h, peer, 1, 5, a); });
  auto two = std::async(std::launch::async, [&] { return swap(h, peer, 2, 9, b); });
  h.events_changed_.await(2);
  h.signal(101, 5); h.take_display_ring();
  assert(h.events_changed_.notices == 1 && "advancing producer must notify real waiters");
  assert(one.get() == gpulink::SwapResult::Released && a == "pr" && "matching producer must wake before present/release");
  h.events_changed_.await(3);
  assert(two.wait_for(0ms) == std::future_status::timeout && "an unrelated producer cannot release a swap");
  h.signal(202, 9); h.take_display_ring();
  assert(two.get() == gpulink::SwapResult::Released && b == "pr");
}
void failures() {
  {
    Host h; h.ready(1, 101); PeerWatcher::Watch peer; uint64_t now = 99;
    assert(h.display_wait(-1, &peer, 1, 1, 0, &now) == kIOReturnTimeout && now == 0);
    h.events_[2].exported = true; h.import_status = RGFX_STATUS_REFUSED;
    assert(h.display_wait(-1, &peer, 2, 1, 1, &now) == kIOReturnNotReady);
  }
  for (bool disconnect : {false, true}) {
    Host h; h.ready(1, 101); PeerWatcher::Watch peer; std::string calls;
    auto pending = std::async(std::launch::async, [&] { return swap(h, peer, 1, 8, calls); });
    h.events_changed_.await(1);
    if (disconnect) {
      std::lock_guard<CountedMutex> hold(h.lock_);
      peer.gone.store(true, std::memory_order_release); h.events_changed_.notify_all();
    } else h.event_unname(1);
    assert(pending.get() == gpulink::SwapResult::WaitFailed && calls.empty() && "cancelled swap must not present or release");
  }
}
int main(int argc, char** argv) {
  const std::string mode = argc > 1 ? argv[1] : "all";
  if (mode == "work") { work(true); return 0; }
  if (mode == "protocol") { protocol(); return 0; }
  if (mode == "broken") { broken(); return 0; }
  if (mode == "reuse") { reuse(); return 0; }
  if (mode == "swaps") { swaps(); return 0; }
  protocol(); reuse(); broken(); imports(); swaps(); failures(); work(false);
  puts("real display drain/import/wait/swap: values, wrap, rearm, reuse, failure and disconnect passed");
}
'''


def harness(source):
    methods = '\n'.join(function(source, signature) for signature in (
        'void take_display_ring()', 'uint64_t display_event(',
        'int32_t display_wait(', 'void event_unname('))
    # Count acquisitions without changing the production locking or predicates.
    methods = methods.replace('std::mutex', 'CountedMutex')
    return PREAMBLE + HOST + methods + '\n};\n' + TESTS


@unittest.skipUnless(os.environ.get('DISPLAY_SIGNAL_RVG'),
                     'requires prepared pinned GPU headers; run focused GPU Host QA')
class DisplaySignalBatch(unittest.TestCase):
    def run_harness(self, source, name, mode='all', symptom=None):
        OUT.mkdir(parents=True, exist_ok=True)
        rvg = Path(os.environ['DISPLAY_SIGNAL_RVG'])
        cpp, binary = OUT / f'{name}.cpp', OUT / name
        cpp.write_text(harness(source))
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-g', '-pthread',
                        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                        '-Wall', '-Wextra', '-Werror', '-I', str(ROOT),
                        '-I', str(rvg / 'crates/reims-vgpu-graphics/include'),
                        '-I', str(rvg / 'guest/kext/src'), str(cpp), '-o', str(binary)],
                       check=True, timeout=90)
        run = subprocess.run([str(binary), mode], text=True, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, timeout=25)
        (OUT / f'{name}.log').write_text(run.stdout)
        print(f'{name}: exit={run.returncode}\n{run.stdout[:1500]}', flush=True)
        if symptom:
            self.assertNotEqual(run.returncode, 0, 'negative control unexpectedly passed')
            self.assertIn(symptom, run.stdout)
        else:
            self.assertEqual(run.returncode, 0, run.stdout)

    def mutate(self, old, new):
        self.assertEqual(SOURCE.count(old), 1)
        return SOURCE.replace(old, new, 1)

    def test_real_dependencies_and_work_bound(self):
        self.run_harness(SOURCE, 'candidate')
        self.run_harness(SOURCE, 'candidate-work', 'work')

    @unittest.skipUnless(os.environ.get('DISPLAY_SIGNAL_BASELINE'), 'requires fixed baseline source')
    def test_fixed_baseline_correctness_and_redundant_work(self):
        baseline = Path(os.environ['DISPLAY_SIGNAL_BASELINE']).read_text()
        self.run_harness(baseline, 'baseline')
        self.run_harness(baseline, 'baseline-work', 'work',
                         'one lock and wake per bounded snapshot')

    def test_missing_tail_flush_is_rejected(self):
        self.run_harness(self.mutate(
            '      flush_signals();  // wake dependents before arming or taking another producer snapshot', ''),
            'no-tail', 'protocol', 'tail snapshot must advance and notify')

    def test_missing_valid_prefix_flush_is_rejected(self):
        self.run_harness(self.mutate(
            '          flush_signals();  // the valid prefix has already been consumed', ''),
            'no-prefix', 'broken', 'valid prefix must survive a broken record')

    def test_reading_reusable_ring_is_rejected(self):
        snapshot = '''        RgfxEventSignalled s = {};
        if (words[0] == RGFX_EVT_EVENT_SIGNALLED && words[1] >= sizeof s)
          memcpy(&s, const_cast<uint8_t*>(rec), sizeof s);
        if (s.obj_id) signals[count++] = s;  // snapshot before publishing reusable ring space
        display_consumed_ += words[1];
        store64(ring + kConsumer, display_consumed_);'''
        early = '''        display_consumed_ += words[1];
        store64(ring + kConsumer, display_consumed_);
        RgfxEventSignalled s = {};
        if (words[0] == RGFX_EVT_EVENT_SIGNALLED && words[1] >= sizeof s)
          memcpy(&s, const_cast<uint8_t*>(rec), sizeof s);
        if (s.obj_id) signals[count++] = s;'''
        self.run_harness(self.mutate(snapshot, early), 'late-copy', 'reuse',
                         'snapshot must precede consumer publication')

    def test_missing_wake_is_rejected(self):
        self.run_harness(self.mutate('      if (advanced) events_changed_.notify_all();',
                                     '      (void)advanced;'),
                         'no-wake', 'swaps', 'advancing producer must notify real waiters')


if __name__ == '__main__':
    unittest.main(verbosity=2)
