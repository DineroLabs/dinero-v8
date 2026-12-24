import os
import pathlib
import stat
import subprocess
import tempfile
import time
import unittest


SCRIPT = (pathlib.Path(__file__).parents[1] / "deploy" /
          "dinero-height-watchdog-log-only")


class TestLegacyWatchdogLogOnly(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        root = pathlib.Path(self.tmp.name)
        self.state = root / "state"
        self.calls = root / "calls"
        self.height = root / "height"
        self.height.write_text("100\n", encoding="utf-8")

        self.systemctl = self._executable(
            "systemctl", '#!/bin/sh\nprintf "systemctl %s\\n" "$*" >> "$CALLS"\nexit 0\n')
        self.cli = self._executable(
            "dinero-cli", '#!/bin/sh\ncat "$HEIGHT_FILE"\n')
        self.logger = self._executable(
            "logger", '#!/bin/sh\nprintf "logger %s\\n" "$*" >> "$CALLS"\n')

    def _executable(self, name, body):
        path = pathlib.Path(self.tmp.name) / name
        path.write_text(body, encoding="utf-8")
        path.chmod(path.stat().st_mode | stat.S_IXUSR)
        return path

    def _run(self, stall_seconds="900"):
        env = {
            **os.environ,
            "STATE": str(self.state),
            "STALL_SECONDS": stall_seconds,
            "SYSTEMCTL": str(self.systemctl),
            "DINERO_CLI": str(self.cli),
            "LOGGER": str(self.logger),
            "CALLS": str(self.calls),
            "HEIGHT_FILE": str(self.height),
        }
        return subprocess.run([str(SCRIPT)], env=env, check=False,
                              text=True, capture_output=True)

    def test_expired_window_logs_but_never_restarts(self):
        self.state.write_text(f"100 {int(time.time()) - 1000}\n", encoding="utf-8")
        result = self._run()
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.calls.read_text(encoding="utf-8")
        self.assertIn("observation only", calls)
        self.assertNotIn("restart", calls.replace("no restart", ""))

    def test_height_progress_resets_without_logging(self):
        self.state.write_text(f"99 {int(time.time()) - 1000}\n", encoding="utf-8")
        result = self._run()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.state.read_text(encoding="utf-8").split()[0], "100")
        calls = self.calls.read_text(encoding="utf-8")
        self.assertNotIn("logger ", calls)

    def test_state_file_is_data_and_never_evaluated(self):
        marker = pathlib.Path(self.tmp.name) / "marker"
        now = int(time.time())
        # `now` and `height` are set in the script, so `set -u` does not stop
        # an evaluated expression that names them.
        for text in (f"100 now[$(touch${{IFS}}{marker})]", f"100 height[$(touch${{IFS}}{marker})]",
                     "100 now", "100 -5", "100 0x10", "100 1 2", "100", "text text", f"100 {'9' * 40}"):
            with self.subTest(text=text):
                self.state.write_text(text + "\n", encoding="utf-8")
                self.calls.write_text("", encoding="utf-8")
                marker.unlink(missing_ok=True)
                result = self._run()
                self.assertFalse(marker.exists(), "text from the state file was run")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stderr, "")
                height, since = self.state.read_text(encoding="utf-8").split()
                self.assertEqual(height, "100")
                self.assertGreaterEqual(int(since), now)
                self.assertNotIn("logger ", self.calls.read_text(encoding="utf-8"))

    def test_leading_zeros_are_decimal(self):
        self.state.write_text(f"100 0{int(time.time()) - 1000}\n", encoding="utf-8")
        result = self._run()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("observation only", self.calls.read_text(encoding="utf-8"))

    def test_service_does_not_run_as_root(self):
        unit = (SCRIPT.parent / (SCRIPT.name + ".service")).read_text(encoding="utf-8").splitlines()
        self.assertIn("User=dinero", unit)
        self.assertIn("StateDirectory=dinero-watchdog", unit)
        self.assertIn('STATE="${STATE:-/var/lib/dinero-watchdog/state}"',
                      SCRIPT.read_text(encoding="utf-8").splitlines())

    def test_unavailable_rpc_does_not_modify_state(self):
        self.cli.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
        before = f"100 {int(time.time()) - 1000}\n"
        self.state.write_text(before, encoding="utf-8")
        result = self._run()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.state.read_text(encoding="utf-8"), before)


if __name__ == "__main__":
    unittest.main()
