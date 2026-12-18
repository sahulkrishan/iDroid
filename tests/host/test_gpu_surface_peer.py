# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the real writer-wait method at completion/peer-loss and timeout exits."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / 'gpu/host/gpu-host.cpp').read_text()


def method(source):
    start = source.index('  template <typename Gone>\n  bool wait_for_surface_writers(')
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


PREAMBLE = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include "gpu/host/surface_writes.hpp"
using idroid::SurfaceWrites;
#define VERBOSE(...) ((void)0)
constexpr unsigned RGFX_CONTEXT_OBJ_ID_SHIFT = 8;
struct Client { unsigned context = 1; uint64_t id = 7; std::atomic<bool> closed{false}; };
struct TrackedMutex {
  std::mutex mutex;
  bool held = false;
  void lock() { mutex.lock(); held = true; }
  void unlock() { held = false; mutex.unlock(); }
};
struct Host {
  TrackedMutex surface_lock_, lock_;
  struct Surface { std::vector<std::pair<uint64_t,uint64_t>> writes; };
  std::map<unsigned,Surface> surfaces_;
  bool completed = false, disconnected = false, timeout = false;
  unsigned waits = 0;
  bool still_runs(uint64_t, uint64_t) { return !completed; }
  struct Waiters {
    Host* host;
    void wait_until(std::unique_lock<TrackedMutex>& lock, uint64_t, uint64_t,
                    std::chrono::steady_clock::time_point, uint64_t) {
      ++host->waits;
      lock.unlock();
      host->disconnected = true;
      host->completed = !host->timeout;
      // Time out this real method without a separate 100 ms polling wake.
      if (host->timeout) std::this_thread::sleep_for(std::chrono::milliseconds(510));
      lock.lock();
    }
  } queue_waiters_{this};
"""
TESTS = r"""
};
int main() {
  for (bool timeout : {false,true}) for (bool vanished : {false,true}) {
    Host h;
    Client c;
    h.timeout = timeout;
    h.surfaces_[1].writes = {{2u << RGFX_CONTEXT_OBJ_ID_SHIFT,9}};
    unsigned checks = 0, posts = 0;
    auto gone = [&] {
      assert(!h.lock_.held && !h.surface_lock_.held);
      ++checks;
      return vanished && h.disconnected;
    };
    if (h.wait_for_surface_writers(c,1,gone)) ++posts;
    assert(!c.closed && h.waits == 1);
    assert(posts == (vanished ? 0u : 1u) && "a departed reader must never post a view");
  }
  Host h;
  Client c;
  unsigned checks = 0;
  assert(h.wait_for_surface_writers(c,1,[&] { ++checks; return true; }));
  assert(checks == 0 && h.waits == 0); // unchanged no-writer fast path
}
"""


class SurfaceWaitPeer(unittest.TestCase):
    def run_harness(self, source, negative=False):
        # Observe lock ownership, keeping the extracted method's predicates intact.
        code = PREAMBLE + method(source).replace('std::mutex', 'TrackedMutex') + TESTS
        with tempfile.TemporaryDirectory() as temporary:
            binary = str(Path(temporary) / 'surface-peer')
            subprocess.run([os.environ.get('CXX', 'c++'), '-x', 'c++', '-std=c++17',
                            '-O1', '-UNDEBUG', '-pthread', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT), '-', '-o', binary], input=code, text=True,
                           check=True, timeout=60)
            result = subprocess.run([binary], stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, timeout=10)
            if negative:
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn('a departed reader must never post a view', result.stdout)
            else:
                self.assertEqual(result.returncode, 0, result.stdout)

    def test_completion_and_timeout_observe_peer_outside_lock(self):
        self.run_harness(SOURCE)

    def test_missing_final_peer_check_is_detected(self):
        self.assertEqual(SOURCE.count('        return !gone();'), 1)
        self.run_harness(SOURCE.replace('        return !gone();',
                                       '        return true;', 1), negative=True)


if __name__ == '__main__':
    unittest.main()
