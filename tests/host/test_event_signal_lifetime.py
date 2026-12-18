#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Actions-only test of the real event lookup, unname and display signal methods.

Gate after the real lookup returns, or during its control-ring publication. The
wire/device is a fixture; it rejects a SET after that object's real destroy.
"""

from pathlib import Path
import os
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / 'gpu/host/gpu-host.cpp').read_text()
OUT = ROOT / 'build/gpu-host-qa/event-signal-lifetime'


def function(source, signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


PREAMBLE = r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "reims_graphics_wire.h"
#include "RgfxSharedEventPorts.hpp"
#include "gpu/host/display_events.hpp"
using idroid::EventPort;
using idroid::DisplayEvents;
using namespace std::chrono_literals;
constexpr int32_t kIOReturnSuccess = 0, kIOReturnNotReady = -3;
#define VERBOSE(...) ((void)0)
template<class... Args> void say(const char*, Args...) {}
struct Bytes { const void* data; size_t size; };
template<class T> Bytes bytes_of(const T& value) { return {&value, sizeof value}; }

struct Gate {
  std::mutex lock;
  std::condition_variable changed;
  bool reached = false, open = false;
  void stop() {
    std::unique_lock<std::mutex> hold(lock);
    reached = true; changed.notify_all();
    assert(changed.wait_for(hold, 3s, [&] { return open; }));
  }
  void await() {
    std::unique_lock<std::mutex> hold(lock);
    assert(changed.wait_for(hold, 3s, [&] { return reached; }));
  }
  void release() { std::lock_guard<std::mutex> hold(lock); open = true; changed.notify_all(); }
};

// Observe the actual mutex attempt, rather than guessing that a worker ran
// from elapsed time. try_lock either acquires the real mutex or reports that
// the publication owns it; a contended lock then waits on that same mutex.
struct ObservedMutex {
  std::mutex mutex;
  std::atomic<unsigned> locks{0};
  std::function<void(bool)> attempt;
  void lock() {
    ++locks;
    const bool acquired = mutex.try_lock();
    if (attempt) attempt(acquired);
    if (!acquired) mutex.lock();
  }
  void unlock() { mutex.unlock(); }
};

class Host {
 public:
  std::mutex device_lock;
  ObservedMutex lock_, display_lock_;
  std::condition_variable events_changed_;
  DisplayEvents display_events_;
  std::map<uint64_t, EventPort> events_;
  uint32_t display_context_ = 2;
  uint64_t display_ids_ = 100, display_queue_ = 7;
  std::set<uint64_t> live;
  std::vector<uint32_t> operations;
  unsigned sets = 0, stale_sets = 0, imports = 0;
  std::function<void()> after_lookup, before_set, before_start, before_import_reply;
  bool display_start() { if (before_start) before_start(); return true; }
  void ready(uint64_t name, uint64_t object, uint64_t value = 0) {
    std::lock_guard<std::mutex> hold(lock_);
    EventPort& port = events_[name]; port.exported = true;
    display_events_.link(port, object); port.imported(value); live.insert(object);
  }
  void post(Bytes message, uint32_t expected = 0, std::vector<uint8_t>* reply = nullptr) {
    RgfxMsgHeader header = {}; memcpy(&header, message.data, sizeof header);
    if (expected) {
      assert(expected == RGFX_EVT_SHARED_EVENT_VALUE && reply);
      ++imports;
      RgfxSharedEventImport imported = {}; memcpy(&imported, message.data, sizeof imported);
      { std::lock_guard<std::mutex> hold(device_lock); live.insert(imported.obj_id); }
      if (before_import_reply) before_import_reply();
      RgfxSharedEventValue answer = {}; answer.status = RGFX_STATUS_OK;
      const auto* bytes = reinterpret_cast<const uint8_t*>(&answer);
      reply->assign(bytes, bytes + sizeof answer);
      return;
    }
    if (header.type == RGFX_CMD_SHARED_EVENT_SET_VALUE && before_set) before_set();
    std::lock_guard<std::mutex> hold(device_lock);
    operations.push_back(header.type);
    if (header.type == RGFX_CMD_SHARED_EVENT_SET_VALUE) {
      RgfxSharedEventSetValue set = {}; memcpy(&set, message.data, sizeof set);
      ++sets; stale_sets += !live.count(set.obj_id);
    } else if (header.type == RGFX_CMD_OBJECT_DESTROY) {
      RgfxObjectDestroy destroy = {}; memcpy(&destroy, message.data, sizeof destroy);
      live.erase(destroy.obj_id);
    }
  }
'''

TESTS = r'''
void cancelled_lookup() {
  Host h; h.ready(1, 101); h.ready(2, 202, 4);
  Gate lookup;
  h.after_lookup = [&] { lookup.stop(); };
  auto signal = std::async(std::launch::async, [&] { return h.display_signal(1, 9); });
  lookup.await();
  h.event_unname(1);  // the real method destroys 101 while the lookup's lock is released
  lookup.release();
  const int32_t result = signal.get();
  assert(h.stale_sets == 0 && "a cancelled lookup must not signal a destroyed GPU event");
  assert(result == kIOReturnNotReady && h.sets == 0);
  assert(h.events_.count(1) == 0 && h.events_.at(2).value == 4);
  h.after_lookup = {};
  assert(h.display_signal(2, 8) == kIOReturnSuccess && h.events_.at(2).value == 8);
}
void replaced_lookup() {
  Host h; h.ready(1, 101);
  Gate lookup;
  h.after_lookup = [&] { lookup.stop(); };
  auto signal = std::async(std::launch::async, [&] { return h.display_signal(1, 9); });
  lookup.await();
  h.event_unname(1);
  h.ready(1, 303, 2);  // the same port name now names a different imported object
  lookup.release();
  assert(signal.get() == kIOReturnNotReady && h.sets == 0 && h.stale_sets == 0 &&
         "a replaced snapshot must not signal either imported object");
  assert(h.events_.at(1).value == 2 && h.live.count(303));
  h.after_lookup = {};
  assert(h.display_signal(1, 10) == kIOReturnSuccess && h.sets == 1);
}
void ready_release_work() {
  Host h; h.ready(1, 101);
  h.lock_.locks = 0;
  for (unsigned value = 1; value <= 128; ++value)
    assert(h.display_signal(1, value) == kIOReturnSuccess);
  printf("ready releases=128 display locks=%u host locks=%u SETs=%u imports=%u\n",
         h.display_lock_.locks.load(), h.lock_.locks.load(), h.sets, h.imports); fflush(stdout);
  assert(h.display_lock_.locks == 128 && "ready release must acquire display lifetime lock only once");
  assert(h.lock_.locks == 384 && "ready release must not repeat its host registry lookup");
  assert(h.sets == 128 && h.imports == 0 && h.stale_sets == 0 && h.events_.at(1).value == 128);
}
void cold_release() {
  Host h; h.events_[1].exported = true;
  assert(h.display_signal(1, 4) == kIOReturnSuccess && h.imports == 1 && h.sets == 1);
  assert(h.events_.at(1).display_ready && h.events_.at(1).value == 4);
  assert(h.display_signal(1, 5) == kIOReturnSuccess && h.imports == 1 && h.sets == 2);
}
void ordered_destroy() {
  Host h; h.ready(1, 101);
  Gate posting;
  h.before_set = [&] { posting.stop(); };
  auto signal = std::async(std::launch::async, [&] { return h.display_signal(1, 9); });
  posting.await();
  std::promise<bool> attempted;
  auto acquired = attempted.get_future();
  h.display_lock_.attempt = [&](bool got) { attempted.set_value(got); };
  auto destroyed = std::async(std::launch::async, [&] { h.event_unname(1); });
  assert(!acquired.get() && "destroy must encounter the signal publication's lifetime lock");
  { std::lock_guard<std::mutex> hold(h.lock_); assert(h.events_.count(1) == 0); }
  posting.release();
  assert(signal.get() == kIOReturnSuccess); destroyed.get();
  assert(h.stale_sets == 0 && h.sets == 1 && h.events_.empty());
  assert(h.operations.size() >= 2 && h.operations[0] == RGFX_CMD_SHARED_EVENT_SET_VALUE &&
         h.operations[1] == RGFX_CMD_OBJECT_DESTROY);
}
void unrelated_invalidation() {
  Host h; h.ready(1, 101); h.ready(2, 202);
  Gate posting;
  h.before_set = [&] { posting.stop(); };
  auto signal = std::async(std::launch::async, [&] { return h.display_signal(1, 9); });
  posting.await();
  std::promise<bool> attempted;
  auto acquired = attempted.get_future();
  h.display_lock_.attempt = [&](bool got) { attempted.set_value(got); };
  auto destroyed = std::async(std::launch::async, [&] { h.event_unname(2); });
  assert(!acquired.get());
  { std::lock_guard<std::mutex> hold(h.lock_);
    assert(h.events_.count(2) == 0 && "unrelated invalidation must precede stalled publication");
  }
  posting.release();
  assert(signal.get() == kIOReturnSuccess); destroyed.get();
  assert(h.live.count(101) == 1 && h.live.count(202) == 0 && h.stale_sets == 0);
}
void cancelled_import(bool during_reply) {
  Host h; h.events_[1].exported = true;
  Gate importing;
  if (during_reply) h.before_import_reply = [&] { importing.stop(); };
  else h.before_start = [&] { importing.stop(); };
  auto imported = std::async(std::launch::async, [&] { return h.display_event(1); });
  importing.await();
  std::promise<bool> attempted;
  auto acquired = attempted.get_future();
  h.display_lock_.attempt = [&](bool got) { attempted.set_value(got); };
  auto destroyed = std::async(std::launch::async, [&] { h.event_unname(1); });
  assert(!acquired.get());
  { std::lock_guard<std::mutex> hold(h.lock_); assert(h.events_.empty()); }
  importing.release();
  assert(imported.get() == 0); destroyed.get();
  assert(h.events_.empty() && h.live.empty() && h.sets == 0);
}
void host_only_lookup(bool missing) {
  Host h; h.ready(1, 101); h.events_[2];
  Gate posting;
  h.before_set = [&] { posting.stop(); };
  auto signal = std::async(std::launch::async, [&] { return h.display_signal(1, 9); });
  posting.await();
  h.display_lock_.attempt = [](bool) {
    assert(false && "invalid names must be rejected before the display lock");
  };
  const uint64_t name = missing ? 55 : 2;
  assert(h.display_event(name) == 0);
  assert(h.display_signal(name, 8) == kIOReturnNotReady);
  h.display_lock_.attempt = {};
  posting.release();
  assert(signal.get() == kIOReturnSuccess && h.stale_sets == 0);
}
void host_only_unname() {
  Host h; h.ready(1, 101); h.events_[2];
  Gate posting;
  h.before_set = [&] { posting.stop(); };
  auto signal = std::async(std::launch::async, [&] { return h.display_signal(1, 9); });
  posting.await();
  h.display_lock_.attempt = [](bool) {
    assert(false && "host-only removal must not wait for device publication");
  };
  h.event_unname(2); h.event_unname(55);
  assert(h.events_.count(2) == 0);
  h.display_lock_.attempt = {};
  posting.release();
  assert(signal.get() == kIOReturnSuccess && h.live.count(101) == 1 && h.stale_sets == 0);
}
void ordinary_signals() {
  Host h;
  assert(h.display_signal(55, 1) == kIOReturnNotReady && h.sets == 0);
  h.ready(1, 101, 7); h.ready(2, 202, 3);
  auto first = std::async(std::launch::async, [&] {
    for (unsigned value = 8; value < 72; ++value) assert(h.display_signal(1, value) == 0);
  });
  auto second = std::async(std::launch::async, [&] {
    for (unsigned value = 4; value < 68; ++value) assert(h.display_signal(2, value) == 0);
  });
  first.get(); second.get();
  assert(h.sets == 128 && h.stale_sets == 0);
  assert(h.events_.at(1).value == 71 && h.events_.at(2).value == 67);
  assert(h.display_signal(1, 2) == 0 && h.events_.at(1).value == 71);
}
int main(int argc, char** argv) {
  if (argc > 1) {
    if (std::string(argv[1]) == "work") ready_release_work();
    else if (std::string(argv[1]) == "replaced") replaced_lookup();
    else if (std::string(argv[1]) == "publication") ordered_destroy();
    else if (std::string(argv[1]) == "local-lookup") host_only_lookup(false);
    else if (std::string(argv[1]) == "local-unname") host_only_unname();
    else cancelled_lookup();
    return 0;
  }
  ordinary_signals(); cancelled_lookup(); replaced_lookup(); cold_release();
  ordered_destroy(); unrelated_invalidation();
  cancelled_import(false); cancelled_import(true);
  host_only_lookup(false); host_only_lookup(true); host_only_unname();
  puts("actual signal/unname: ordinary, monotonic, cancelled lookup and publication lifetime passed");
}
'''


def harness(source):
    methods = '\n'.join(function(source, signature) for signature in (
        'uint64_t display_event(', 'void event_unname(', 'int32_t display_signal('))
    # Same gate in the parent and candidate: precisely after lookup releases its lock.
    lookup = ('    if (!obj) obj = display_event(name);' if
              '    if (!obj) obj = display_event(name);' in methods else
              '    const uint64_t obj = display_event(name);')
    assert methods.count(lookup) == 1
    methods = methods.replace(lookup, lookup + '\n    if (after_lookup) after_lookup();', 1)
    # Observe the real display/registry mutex attempts; neither becomes a fake lock.
    methods = methods.replace('std::lock_guard<std::mutex> display(display_lock_);',
                              'std::lock_guard<ObservedMutex> display(display_lock_);')
    result = PREAMBLE + methods + '\n};\n' + TESTS
    result = result.replace('std::lock_guard<std::mutex> hold(lock_);',
                            'std::lock_guard<ObservedMutex> hold(lock_);')
    return result.replace('std::lock_guard<std::mutex> hold(h.lock_);',
                          'std::lock_guard<ObservedMutex> hold(h.lock_);')


@unittest.skipUnless(os.environ.get('DISPLAY_SIGNAL_RVG'),
                     'requires prepared pinned GPU headers; run focused GPU Host QA')
class EventSignalLifetime(unittest.TestCase):
    def run_harness(self, source, name, negative=False, mode=None, assertion=None):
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
        run = subprocess.run([str(binary)] + ([mode or 'cancelled'] if negative or mode else []),
                             text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=15)
        (OUT / f'{name}.log').write_text(run.stdout)
        print(f'{name}: exit={run.returncode}\n{run.stdout[:1500]}', flush=True)
        if negative:
            self.assertNotEqual(run.returncode, 0)
            self.assertIn(assertion or 'a cancelled lookup must not signal a destroyed GPU event',
                          run.stdout)
        else:
            self.assertEqual(run.returncode, 0, run.stdout)

    def test_real_lifecycle(self):
        self.run_harness(SOURCE, 'candidate')

    def test_ready_release_has_one_lifetime_lock_and_no_import(self):
        self.run_harness(SOURCE, 'ready-release', mode='work')
        original = function(SOURCE, 'int32_t display_signal(')
        start = original.index('    uint64_t obj = 0;')
        end = original.index('    if (!obj) return kIOReturnNotReady;')
        redundant = original[:start] + '    const uint64_t obj = display_event(name);\n' + original[end:]
        self.run_harness(SOURCE.replace(original, redundant, 1), 'duplicate-release-lock',
                         negative=True, mode='work',
                         assertion='ready release must acquire display lifetime lock only once')

    def test_replaced_snapshot_identity_is_required(self):
        original = function(SOURCE, 'int32_t display_signal(')
        check = ' || it->second.display_obj != obj'
        self.assertEqual(original.count(check), 1)
        mutated = SOURCE.replace(original, original.replace(check, '', 1), 1)
        self.run_harness(mutated, 'missing-snapshot-identity', negative=True, mode='replaced',
                         assertion='a replaced snapshot must not signal either imported object')

    @unittest.skipUnless(os.environ.get('DISPLAY_SIGNAL_BASELINE'), 'requires fixed baseline source')
    def test_real_old_signal_rejects_the_same_interleaving(self):
        baseline = Path(os.environ['DISPLAY_SIGNAL_BASELINE']).read_text()
        self.run_harness(baseline, 'before', negative=True)

    def test_signal_identity_check_without_publication_hold_is_not_enough(self):
        signature = 'int32_t display_signal('
        original = function(SOURCE, signature)
        hold = '    std::lock_guard<std::mutex> display(display_lock_);\n'
        self.assertEqual(original.count(hold), 1)
        mutated = SOURCE.replace(original, original.replace(hold, '', 1), 1)
        self.run_harness(mutated, 'missing-publication-hold', negative=True, mode='publication',
                         assertion="destroy must encounter the signal publication's lifetime lock")

    def test_local_lookup_preflight_is_independent_of_stalled_publication(self):
        preflight = '''    // Reject host-only names without waiting for an unrelated device post.
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = events_.find(name);
      if (it == events_.end() || !it->second.exported) return 0;
    }
'''
        self.assertEqual(SOURCE.count(preflight), 1)
        self.run_harness(SOURCE.replace(preflight, '', 1), 'missing-local-preflight',
                         negative=True, mode='local-lookup',
                         assertion='invalid names must be rejected before the display lock')

    def test_host_only_removal_needs_no_device_lock(self):
        early = '    if (!e.display_obj && !e.exported && !e.exporting) return;\n'
        self.assertEqual(SOURCE.count(early), 1)
        self.run_harness(SOURCE.replace(early, '', 1), 'missing-host-only-return',
                         negative=True, mode='local-unname',
                         assertion='host-only removal must not wait for device publication')


if __name__ == '__main__':
    unittest.main()
