"""Run the built Zippy binary against isolated temporary projects."""

import errno
import fcntl
import json
import os
from pathlib import Path
import pty
import re
import select
import shlex
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unittest


def save_file(path, text):
    """Simulate an editor's atomic save with a distinct modification time."""
    replacement = path.with_suffix(".new")
    replacement.write_text(text, encoding="utf-8")
    timestamp = path.stat().st_mtime_ns + 1_000_000_000
    os.utime(replacement, ns=(timestamp, timestamp))
    replacement.replace(path)


class ZippyTests(unittest.TestCase):
    def setUp(self):
        project = tempfile.TemporaryDirectory(prefix="zippy test ")
        self.addCleanup(project.cleanup)
        self.project = Path(project.name).resolve()

    def cli(self, *args, check=True):
        return subprocess.run(
            [ZIPPY, *args], cwd=self.project, capture_output=True, text=True,
            check=check, timeout=5,
        )

    def configure(self, **settings):
        config = {"delay": 50_000, **settings}
        (self.project / "Zippy.json").write_text(json.dumps(config), encoding="utf-8")

    def wait_for(self, condition, message):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if condition():
                return
            time.sleep(0.02)
        self.fail(message)

    def test_cli(self):
        help_text = self.cli("--help").stdout
        self.assertIn("--config", help_text)
        self.assertEqual(help_text, self.cli("--h").stdout)
        self.assertEqual(self.cli("--version").stdout, self.cli("--v").stdout)

        defaults = self.cli("--config").stdout
        self.assertIn("(defaults)", defaults)
        self.assertIn("delay (us): 1000000", defaults)
        self.assertIn("save_log : false", defaults)

        missing = self.cli("missing.txt", check=False)
        self.assertEqual(missing.returncode, 1)
        self.assertIn("path not found", missing.stderr)

        self.cli("--gen")
        config = json.loads((self.project / "Zippy.json").read_text(encoding="utf-8"))
        self.assertIn("{file}", config["cmd"])
        active = self.cli("--config").stdout
        self.assertIn("(from Zippy.json)", active)
        self.assertIn(config["cmd"], active)

    def test_reload_and_logging(self):
        watched = self.project / "watched file.txt"
        watched.write_text("first version\n", encoding="utf-8")
        self.configure(
            cmd="""printf 'working directory: %s\\n' "{dir}"; cat "{file}"; echo child-error >&2; exit 7""",
            save_log=True,
            log_path="watch.log",
        )
        log = self.project / "watch.log"
        watcher = subprocess.Popen(
            [ZIPPY, watched.name], cwd=self.project, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )

        def log_has(text):
            return log.exists() and text in log.read_text(encoding="utf-8")

        try:
            self.wait_for(lambda: log_has("Run #1 exited with code 7"), "First run did not report its failure")
            save_file(watched, "second version\n")
            self.wait_for(lambda: log_has("Run #2 exited with code 7"), "File save did not trigger a new run")
        finally:
            if watcher.poll() is None:
                watcher.terminate()
            try:
                stdout, stderr = watcher.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                watcher.kill()
                watcher.communicate()
                raise

        self.assertEqual(watcher.returncode, 128 + signal.SIGTERM, stderr)
        self.assertEqual(stdout.count(f"working directory: {self.project}"), 2)
        self.assertEqual(stdout.count("first version\n"), 1)
        self.assertEqual(stdout.count("second version\n"), 1)
        self.assertEqual(stderr.splitlines().count("child-error"), 2)
        self.assertEqual(stderr.count("Changed watched file.txt -> restarting"), 1)
        self.assertNotIn("\x1b", stderr)

        saved = self.cli("--log").stdout
        self.assertIn("first version", saved)
        self.assertIn("second version", saved)
        self.assertEqual(saved.splitlines().count("child-error"), 2)
        self.cli("--clear")
        cleared = self.cli("--log").stdout
        self.assertNotIn("first version", cleared)
        self.assertNotIn("second version", cleared)

    def test_terminal_dashboard(self):
        watched = self.project / "app.txt"
        watched.write_text("first run", encoding="utf-8")
        # Use a lock in place of a server port. A second instance cannot start
        # until the previous instance releases the lock or Zippy kills it.
        (self.project / "app.py").write_text(
            "import fcntl, pathlib, signal, time\n"
            "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
            "with open('app.lock', 'w') as lock:\n"
            "    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)\n"
            "    print(pathlib.Path('app.txt').read_text(), flush=True)\n"
            "    time.sleep(20)\n",
            encoding="utf-8",
        )
        command = f"{shlex.quote(sys.executable)} app.py; exit $?"
        self.configure(cmd=command)
        pid, terminal = pty.fork()
        if pid == 0:
            os.chdir(self.project)
            os.environ["TERM"] = "xterm-256color"
            os.environ.pop("NO_COLOR", None)
            fcntl.ioctl(1, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 100, 0, 0))
            os.execv(ZIPPY, [ZIPPY, watched.name])

        output = bytearray()
        status = None

        def screen():
            while select.select([terminal], [], [], 0)[0]:
                try:
                    data = os.read(terminal, 4096)
                except OSError as error:
                    if error.errno == errno.EIO:
                        break
                    raise
                if not data:
                    break
                output.extend(data)
            text = re.sub(r"\x1b\[[0-9;]*m", "", output.decode(errors="replace"))
            # Zippy erases its old status row before printing anything new.
            return "\n".join(line.split("\r\x1b[2K")[-1].rstrip("\r") for line in text.split("\n"))

        def has_exited():
            nonlocal status
            waited, result = os.waitpid(pid, os.WNOHANG)
            if waited == pid:
                status = result
            return status is not None

        try:
            self.wait_for(lambda: "first run\nRunning #1" in screen(), "Initial dashboard did not render")
            save_file(watched, "second run")
            self.wait_for(lambda: "second run\nRunning #2" in screen(), "Dashboard did not show the replacement process")
            view = screen()
            self.assertIn("app.txt changed  /  restarting as #2", view)
            self.assertEqual(view.count(command), 1, view)
            self.assertEqual(view.count("Ctrl+C to stop"), 1, view)

            os.write(terminal, b"\x03")
            self.wait_for(has_exited, "Ctrl+C did not stop Zippy")
            self.assertTrue(os.WIFEXITED(status))
            self.assertEqual(os.WEXITSTATUS(status), 128 + signal.SIGINT)
            self.assertIn("Stopped", screen())
            self.assertNotIn("Ctrl+C to stop", screen())
            with (self.project / "app.lock").open("r") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        finally:
            try:
                if status is None:
                    os.kill(pid, signal.SIGTERM)
                    self.wait_for(has_exited, "Zippy did not stop after SIGTERM")
            finally:
                if status is None:
                    os.kill(pid, signal.SIGKILL)
                    os.waitpid(pid, 0)
                os.close(terminal)


if __name__ == "__main__":
    ZIPPY = str(Path(sys.argv.pop(1)).resolve())
    unittest.main()
