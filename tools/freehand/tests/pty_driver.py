"""Run `freehand` as a person does: its own process in a pseudo-terminal, so it takes the full screen. repl_driver
hands the UI a console and so never reaches that mode; what a terminal is left in afterwards only shows here."""
from __future__ import annotations

import os
import re
import sys
import threading
import time
from pathlib import Path

_WINDOWS = os.name == "nt"
if _WINDOWS:
    from winpty import PtyProcess as _WinPty


class _WinProc:
    """The parts of subprocess.Popen the tests use, over a ConPTY process."""

    def __init__(self, pty) -> None:
        self._pty = pty

    def poll(self):
        try:
            return None if self._pty.isalive() else self._pty.exitstatus
        except Exception:
            return 0

    def wait(self, timeout: float | None = None) -> int:
        end = None if timeout is None else time.time() + timeout
        while self._pty.isalive():
            if end is not None and time.time() >= end:
                raise TimeoutError("the terminal did not exit")
            time.sleep(0.05)
        return self._pty.exitstatus

    def kill(self) -> None:
        try:
            self._pty.terminate(force=True)
        except Exception:
            pass


class Pty:
    def __init__(self, args: list[str], cwd: Path, env: dict[str, str], cols: int = 100, rows: int = 30) -> None:
        if _WINDOWS:
            self.master = None
            self._pty = _WinPty.spawn([sys.executable, "-m", "freehand", *args], cwd=str(cwd), env=env,
                                      dimensions=(rows, cols))
            self.proc = _WinProc(self._pty)
        else:
            import fcntl
            import struct
            import subprocess
            import termios
            master, slave = os.openpty()
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
            self.master = master
            self.proc = subprocess.Popen([sys.executable, "-m", "freehand", *args], cwd=cwd, env=env, stdin=slave,
                                         stdout=slave, stderr=slave, start_new_session=True, close_fds=True)
            os.close(slave)
        self._buf = bytearray()
        self._lock = threading.Lock()
        threading.Thread(target=self._read, daemon=True).start()

    def _read_chunk(self) -> bytes:
        """The next output from the terminal, as bytes; empty when it has ended."""
        if _WINDOWS:
            try:
                chunk = self._pty.read(65536)
            except EOFError:
                return b""
            return chunk.encode("utf-8", "replace") if isinstance(chunk, str) else chunk
        return os.read(self.master, 65536)

    def _read(self) -> None:
        while True:
            try:
                data = self._read_chunk()
            except Exception:
                return
            if not data:
                return
            with self._lock:
                self._buf += data
            if b"\x1b[6n" in data:              # answer prompt_toolkit's cursor position query as a terminal would
                self._raw_write(b"\x1b[1;1R")

    def _raw_write(self, data: bytes) -> None:
        if _WINDOWS:
            self._pty.write(data.decode("utf-8", "replace"))
        else:
            os.write(self.master, data)

    @property
    def raw(self) -> str:
        with self._lock:
            return self._buf.decode("utf-8", "replace")

    @property
    def text(self) -> str:
        """The output without escape sequences, for looking for words in it."""
        return re.sub(r"\x1b\[[0-9;?<>=]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(\x07|\x1b\\)|\x1b[()][A-Z0-9]|\x1b[=>78]",
                      "", self.raw)

    def send(self, keys: str) -> None:
        self._raw_write(keys.encode())

    def wait_for(self, words: str, timeout: float = 20.0) -> None:
        end = time.time() + timeout
        while time.time() < end:
            if words in self.text:
                return
            if self.proc.poll() is not None:
                break
            time.sleep(0.05)
        raise AssertionError(f"{words!r} did not appear; the screen had:\n{self.text[-3000:]}")

    def wait_exit(self, timeout: float = 20.0) -> int:
        try:
            return self.proc.wait(timeout)
        finally:
            time.sleep(0.2)                     # the reader drains what was written last

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.kill()
            try:
                self.proc.wait(5)
            except Exception:
                pass
        if _WINDOWS:
            try:
                self._pty.close()
            except Exception:
                pass
        else:
            try:
                os.close(self.master)
            except OSError:
                pass

    def mode(self, number: int) -> bool | None:
        """Whether the program left DEC private mode *number* set (h) or reset (l), by the last time it said."""
        found = re.findall(r"\x1b\[\?([0-9;]+)([hl])", self.raw)
        last = None
        for nums, act in found:
            if str(number) in nums.split(";"):
                last = act == "h"
        return last


def environment(home: Path, freehand_home: Path, **extra: str) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.endswith("_API_KEY")}
    env.update(HOME=str(home), FREEHAND_HOME=str(freehand_home), TERM="xterm-256color", LANG="en_US.UTF-8",
               PYTHONPATH=str(Path(__file__).resolve().parents[1] / "src"), **extra)
    env.pop("NO_COLOR", None)
    return env
