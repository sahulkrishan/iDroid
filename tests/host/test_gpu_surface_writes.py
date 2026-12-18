# SPDX-License-Identifier: GPL-3.0-or-later
"""Existing pending-write and target-wakeup fixtures, without GPU or firmware."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]
class SurfaceWritesTest(unittest.TestCase):
    def test_existing_surface_and_queue_waiter_fixtures(self):
        with tempfile.TemporaryDirectory() as temporary:
            for name in ('surfacewritestest', 'queuewaiterstest'):
                with self.subTest(name=name):
                    output = str(Path(temporary) / name)
                    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-UNDEBUG',
                                    '-pthread', str(ROOT / 'tests/host' / (name + '.cpp')),
                                    '-o', output], check=True, timeout=90)
                    subprocess.run([output], check=True, timeout=30)
if __name__ == '__main__':
    unittest.main()
