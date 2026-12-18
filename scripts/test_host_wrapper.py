# SPDX-License-Identifier: GPL-3.0-or-later

from __future__ import annotations

import os
import shlex
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent
TEST_GUEST_SH = REPO_ROOT / "scripts" / "test-guest.sh"
TEST_HOST_SH = REPO_ROOT / "scripts" / "test-host.sh"

EXPECTED_HOST_ORDER = [
    "machotest",
    "loaderheadertest",
    "pathtest",
    "credtest",
    "proccredtest",
    "fdtest",
    "proclifecycle",
    "procsignaltest",
    "waittest",
    "socktest",
    "netiftest",
    "stattest",
    "xattrtest",
    "pkgspawntest",
    "bundletest",
    "bluetoothtest",
    "bluetoothaudiotest",
    "audiolinktest",
    "torchtest",
    "wifitest",
    "fileporttest",
    "sensorstest",
    "msgtest",
    "psettest",
    "memobjtest",
    "memobjsparsetest",
    "memobjsnapshotpintest",
    "memobjsharedsnapshottest",
    "identitytest",
    "deviceidtest",
    "iokittest",
    "scalertest",
    "signtest",
    "semtest",
    "codesigntest",
    "vmforktest",
    "knownfiletest",
    "sysctltest",
    "framehinttest",
    "gpulocktest",
    "frametracetest",
    "framepacetest",
    "swapimagestest",
    "peerwatchtest",
    "keventidletest",
    "signalkevtest",
    "keventdeletetest",
    "keventservicetest",
    "vulkanadapttest",
    "vulkanshimtest",
    "gpuperftest",
    "cputopotest",
    "iosurfacetest",
    "avcseektest",
    "videosurfacetest",
    "plainformtest",
    "panelreadtest",
    "displaysockettest",
    "regiontest",
    "akstest",
    "acmtest",
    "commpagetest",
    "aiotest",
    "shareabletest",
    "threadinfotest",
    "tsdtest",
    "pacgatest",
    "shmtest",
    "inocachetest",
    "procpathtest",
    "fchmodexttest",
    "semopentest",
    "displayrefreshtest",
    "displaygatetest",
    "displayeventstest",
    "clipboardrestoretest",
    "coalitionpolicytest",
    "systemeventtest",
    "diskimagetest",
    "mmaptailtest",
    "workqueue_pending",
    "sandboxtest",
    "keventactivetest",
    "workqtest",
    "locktest",
]


def write_executable(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    path.chmod(0o755)


class HostWrapperTest(unittest.TestCase):
    def make_workspace(
        self,
        *,
        failing_tests: set[str] | None = None,
        done_tests: set[str] | None = None,
        custom_test_host: str | None = None,
    ) -> tuple[Path, Path]:
        failing = failing_tests or set()
        printers = {"aiotest", "locktest"} if done_tests is None else done_tests

        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name) / "ws"
        (root / "scripts").mkdir(parents=True)
        shutil.copy2(TEST_GUEST_SH, root / "scripts" / "test-guest.sh")
        if custom_test_host is None:
            shutil.copy2(TEST_HOST_SH, root / "scripts" / "test-host.sh")
        else:
            write_executable(root / "scripts" / "test-host.sh", custom_test_host)

        write_executable(root / "scripts" / "run.sh", "#!/bin/sh\nprintf 'done\\n'\n")
        (root / "scripts" / "device.sh").write_text("", encoding="utf-8")
        write_executable(root / "tests" / "host" / "triagelogtest.sh", "#!/bin/sh\nexit 0\n")

        log_path = root / "exec.log"
        for name in EXPECTED_HOST_ORDER:
            lines = ["#!/bin/sh", f'printf "%s\\n" "{name}" >> "{log_path}"']
            if name in failing:
                lines.append("exit 1")
            else:
                if name in printers:
                    lines.append("printf 'done\\n'")
                lines.append("exit 0")
            write_executable(root / "build" / "host" / name, "\n".join(lines) + "\n")

        return root, log_path

    def run_guest_wrapper(self, root: Path, *args: str, cxx_host: Path | None = None) -> subprocess.CompletedProcess:
        env = {
            **os.environ,
            "IDROID_TARGET": "local",
            "IDROID_PREPARE": "skip",
            "ANDROID_NDK": str(root / "no-such-ndk"),
        }
        if cxx_host is not None:
            env["CXX_HOST"] = str(cxx_host)
        return subprocess.run(
            ["/bin/sh", str(root / "scripts" / "test-guest.sh"), *args],
            cwd=str(root),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )

    def test_guest_requires_success_and_done(self):
        root, _ = self.make_workspace()
        for output in ("done", "not done"):
            for status in (0, 17):
                with self.subTest(output=output, status=status):
                    write_executable(root / "scripts" / "run.sh",
                                     f"#!/bin/sh\necho '{output}' >&2\nexit {status}\n")
                    res = self.run_guest_wrapper(root, "--no-host", "foundation")
                    passed = output == "done" and status == 0
                    self.assertEqual(res.returncode, 0 if passed else 1, res.stdout)
                    self.assertEqual(res.stdout.strip(),
                                     "ok      foundation" if passed else "FAILED  foundation")

    def test_host_execution_order_and_success(self):
        root, log_path = self.make_workspace()
        res = self.run_guest_wrapper(root)
        self.assertEqual(res.returncode, 0, res.stdout)
        self.assertIn("ok      locktest (host)", res.stdout)
        ran = log_path.read_text(encoding="utf-8").splitlines()
        self.assertEqual(ran, EXPECTED_HOST_ORDER)

    def test_missing_prebuilt_uses_native_fallback(self):
        root, log_path = self.make_workspace()
        for name in ("memobjsparsetest", "tsdtest"):
            (root / "build" / "host" / name).unlink()
        compiler = root / "native-compiler"
        program = f'#!/bin/sh\nprintf "%s\\n" "${{0##*/}}" >> {shlex.quote(str(log_path))}\n'
        write_executable(compiler, "#!/bin/sh\n"
                         "while [ \"$#\" -gt 0 ]; do\n"
                         "  if [ \"$1\" = -o ]; then shift; output=$1; break; fi\n"
                         "  shift\n"
                         "done\n"
                         "[ -n \"${output:-}\" ] || exit 2\n"
                         f"printf '%s' {shlex.quote(program)} > \"$output\"\n"
                         "chmod 755 \"$output\"\n")
        res = self.run_guest_wrapper(root, cxx_host=compiler)
        self.assertEqual(res.returncode, 0, res.stdout)
        self.assertIn("ok      locktest (host)", res.stdout)
        self.assertEqual(log_path.read_text(encoding="utf-8").splitlines(), EXPECTED_HOST_ORDER)

    def test_machotest_failure_fails_even_when_aiotest_prints_done(self):
        root, _ = self.make_workspace(failing_tests={"machotest"})
        res = self.run_guest_wrapper(root)
        self.assertNotEqual(res.returncode, 0, res.stdout)
        self.assertIn("FAILED  locktest (host)", res.stdout)
        self.assertNotIn("ok      locktest (host)", res.stdout)

    def test_failure_after_aiotest_done_still_fails(self):
        root, _ = self.make_workspace(failing_tests={"shareabletest"})
        res = self.run_guest_wrapper(root)
        self.assertNotEqual(res.returncode, 0, res.stdout)
        self.assertIn("FAILED  locktest (host)", res.stdout)
        self.assertNotIn("ok      locktest (host)", res.stdout)

    def test_wrapper_checks_exit_status_when_aiotest_runs_before_failing_machotest(self):
        # Directly simulate a host runner where aiotest prints "done" first and machotest then fails.
        stub_runner = (
            "#!/bin/sh\n"
            "set -e\n"
            "build/host/aiotest\n"
            "build/host/machotest\n"
        )
        root, log_path = self.make_workspace(
            failing_tests={"machotest"},
            done_tests={"aiotest"},
            custom_test_host=stub_runner,
        )
        res = self.run_guest_wrapper(root)
        self.assertNotEqual(res.returncode, 0, res.stdout)
        self.assertIn("FAILED  locktest (host)", res.stdout)
        self.assertNotIn("ok      locktest (host)", res.stdout)
        self.assertEqual(
            log_path.read_text(encoding="utf-8").splitlines(),
            ["aiotest", "machotest"],
        )

    def test_wrapper_fails_when_host_runner_exits_zero_without_done(self):
        root, _ = self.make_workspace(done_tests=set())
        res = self.run_guest_wrapper(root)
        self.assertNotEqual(res.returncode, 0, res.stdout)
        self.assertIn("FAILED  locktest (host)", res.stdout)
        self.assertNotIn("ok      locktest (host)", res.stdout)


if __name__ == "__main__":
    unittest.main()
