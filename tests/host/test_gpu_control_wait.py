# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the carried control-wait regression through normal host Python CI discovery."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]
CODE = '#include "gpu/host/control_wait.hpp"\n#include <cstdio>\n#include <cstdlib>\nvoid check(bool ok) { if (!ok) std::abort(); }\nvoid test_submit_close() {\n  std::mutex mutex;\n  std::condition_variable changed;\n  std::atomic<bool> closed{false};\n  bool done = false;\n  unsigned polls = 0;\n  std::unique_lock<std::mutex> hold(mutex);\n  auto gone = [&] {\n    check(!hold.owns_lock());\n    ++polls;\n    return true;\n  };\n\n  // Detach has notified after registration, before the submitter starts waiting.\n  closed = true;\n  changed.notify_one();\n  check(!idroid::wait_for_control_reply(hold, changed, done, &closed, gone));\n  check(hold.owns_lock() && polls == 0);\n\n  // An answer delivered before the submitter reacquires the lock wins over close.\n  done = true;\n  check(idroid::wait_for_control_reply(hold, changed, done, &closed, gone));\n  check(hold.owns_lock() && polls == 0);\n  std::puts("GPU control replies: close before wait skips polling; delivered answer wins");\n}\nint main(){ test_submit_close(); }\n'
class ControlWaitTest(unittest.TestCase):
    def test_detach_before_wait_and_completed_reply(self):
        with tempfile.TemporaryDirectory() as temporary:
            output = str(Path(temporary) / 'control-wait')
            subprocess.run([os.environ.get('CXX', 'c++'), '-x', 'c++', '-std=c++17',
                            '-pthread', '-UNDEBUG', '-I', str(ROOT), '-', '-o', output],
                           input=CODE, text=True, check=True, timeout=60)
            subprocess.run([output], check=True, timeout=10)
if __name__ == '__main__':
    unittest.main()
