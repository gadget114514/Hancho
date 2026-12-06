"""Cross-platform process and file-locking helpers (stdlib-only) for Windows and POSIX."""
from __future__ import annotations

import contextlib
import os
import re
import shutil
import signal
import subprocess
import time
from pathlib import Path
from typing import IO, Any, Iterator

try:
    import fcntl
except ImportError:
    fcntl = None  # type: ignore[assignment]

try:
    import msvcrt
except ImportError:
    msvcrt = None  # type: ignore[assignment]


@contextlib.contextmanager
def file_lock(f: IO[Any], *, nonblocking: bool = False) -> Iterator[None]:
    """Acquire an exclusive advisory/mandatory file lock across processes."""
    if fcntl is not None:
        flags = fcntl.LOCK_EX | (fcntl.LOCK_NB if nonblocking else 0)
        fcntl.flock(f, flags)
        try:
            yield
        finally:
            fcntl.flock(f, fcntl.LOCK_UN)
        return

    if msvcrt is not None and os.name == "nt":
        fd = f.fileno()
        mode = msvcrt.LK_NBLCK if nonblocking else msvcrt.LK_LOCK
        # Ensure at least 1 byte exists for msvcrt.locking at offset 0.
        f.seek(0, os.SEEK_END)
        if f.tell() == 0:
            f.write(b"\0" if "b" in getattr(f, "mode", "") else "\0")
            f.flush()
        f.seek(0)
        deadline = time.monotonic() + 30.0
        while True:
            try:
                msvcrt.locking(fd, mode, 1)
                break
            except OSError as exc:
                if nonblocking:
                    raise BlockingIOError("file is locked by another process") from exc
                if time.monotonic() >= deadline:
                    raise TimeoutError("timed out waiting for file lock") from exc
                time.sleep(0.05)
        try:
            yield
        finally:
            try:
                f.seek(0)
                msvcrt.locking(fd, msvcrt.LK_UNLCK, 1)
            except OSError:
                pass
        return

    yield


def is_file_locked(path: Path) -> bool:
    """Return True if another process currently holds a lock on ``path``."""
    if not path.exists():
        return False
    if fcntl is not None:
        try:
            fd = os.open(path, os.O_RDONLY)
        except OSError:
            return False
        try:
            fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        except OSError:
            return True
        else:
            fcntl.flock(fd, fcntl.LOCK_UN)
            return False
        finally:
            os.close(fd)

    if msvcrt is not None and os.name == "nt":
        try:
            with open(path, "r+b") as f:
                f.seek(0)
                try:
                    msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
                except OSError:
                    return True
                else:
                    try:
                        f.seek(0)
                        msvcrt.locking(f.fileno(), msvcrt.LK_UNLCK, 1)
                    except OSError:
                        pass
                    return False
        except OSError:
            return False

    return False


def shell_argv(command: str) -> list[str]:
    """Build the OS shell argv to execute ``command``."""
    if os.name != "nt":
        shell = shutil.which("bash") or shutil.which("sh") or "bash"
        return [shell, "-lc", command]

    ps = find_pwsh()
    if not ps:
        seen = _pwsh_choice.get("seen") or []
        detail = ", ".join(f"{p} (major {v})" for p, v in seen) if seen else "not found"
        raise RuntimeError("PowerShell 7 or later (pwsh) is required: " + detail
                           + ". Install it (winget install Microsoft.PowerShell) or put pwsh.exe on PATH.")
    # PowerShell 7 writes UTF-8 without a BOM by default; pin it for redirection (> and >>) too.
    utf8_prefix = (
        "$PSDefaultParameterValues['Out-File:Encoding'] = 'utf8NoBOM'; "
        "$PSDefaultParameterValues['Set-Content:Encoding'] = 'utf8NoBOM'; "
        "$PSDefaultParameterValues['Add-Content:Encoding'] = 'utf8NoBOM'; "
        "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false); "
        "$OutputEncoding = [Console]::OutputEncoding; "
    )
    return [ps, "-NoProfile", "-NonInteractive", "-Command", utf8_prefix + command]


_pwsh_choice: dict[str, Any] = {}


def pwsh_major(path: str) -> int | None:
    """The major version *path* reports, or None when it cannot be asked."""
    try:
        done = subprocess.run([path, "-NoProfile", "-NonInteractive", "-Command",
                               "$PSVersionTable.PSVersion.Major"], capture_output=True, text=True, timeout=15)
    except (OSError, subprocess.SubprocessError):
        return None
    match = re.search(r"\d+", done.stdout or "")
    return int(match.group()) if match else None


def find_pwsh() -> str | None:
    """PowerShell 7 or later, on PATH or where its installers put it. PowerShell 5.1 is never used.

    The answer is checked once per process: each shell call must not pay for a version probe."""
    if "path" in _pwsh_choice:
        return _pwsh_choice["path"]
    seen: list[tuple[str, int | None]] = []
    candidates = [shutil.which("pwsh")]
    candidates += [
        str(Path(os.environ.get("LOCALAPPDATA") or "") / "Programs" / "pwsh" / "pwsh.exe"),
        str(Path(os.environ.get("ProgramFiles") or "") / "PowerShell" / "7" / "pwsh.exe"),
        str(Path(os.environ.get("ProgramW6432") or "") / "PowerShell" / "7" / "pwsh.exe"),
    ]
    for candidate in candidates:
        if not candidate or not Path(candidate).is_file():
            continue
        major = pwsh_major(candidate)
        seen.append((candidate, major))
        if major is not None and major >= 7:
            _pwsh_choice.update(path=candidate, version=major)
            return candidate
    _pwsh_choice.update(path=None, seen=seen)
    return None


def popen_new_group_kwargs() -> dict[str, Any]:
    """Return subprocess.Popen kwargs to isolate the child in its own process group."""
    if os.name == "nt":
        return {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP}
    return {"start_new_session": True}


def kill_process_tree(proc: subprocess.Popen[Any], *, force: bool = True) -> None:
    """Terminate ``proc`` and all of its descendants."""
    if proc.poll() is not None:
        return
    if os.name == "nt":
        args = ["taskkill", "/T", "/PID", str(proc.pid)]
        if force:
            args.insert(1, "/F")
        try:
            subprocess.run(
                args,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=10,
                check=False,
            )
            return
        except Exception:  # noqa: BLE001
            pass
        try:
            proc.kill() if force else proc.terminate()
        except OSError:
            pass
        return

    sig = signal.SIGKILL if force else signal.SIGTERM
    try:
        os.killpg(proc.pid, sig)
    except (ProcessLookupError, PermissionError, OSError):
        pass
