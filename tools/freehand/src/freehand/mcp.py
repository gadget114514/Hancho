"""MCP servers, reached from the command line: `freehand mcp tools <server>`, `freehand mcp call <server> <tool>`.

Freehand gives the model one tool, bash, and that does not change here. A session whose person has set up MCP
servers is told their names and these two commands in its first message; the model lists a server's tools when it
wants them and calls one like any other command. No tool schema is in the context until the model asks for it.

Servers are named under "mcp_servers" in ~/.freehand/config.json:

    {"mcp_servers": {"files": {"command": "npx", "args": ["-y", "some-mcp-server"], "env": {"TOKEN": "${MY_TOKEN}"}},
                     "docs":  {"url": "https://example.com/mcp", "headers": {"Authorization": "Bearer ${DOCS_TOKEN}"}}}}

A server with "command" is started for each call (or kept in one process when "persistent") and spoken to over its
standard input and output; one with "url" is spoken to over HTTP (the streamable HTTP transport: a POST per message,
answered as JSON or as an event stream).
A server with "persistent" keeps one process alive behind a Unix socket (POSIX) or a named pipe (Windows), and its
`timeout`/`timeout_s` (or `--timeout`) says how long a call may wait; Hancho waits 600 s by default. Server stderr is
kept under ~/.freehand/mcp for `freehand mcp ping` and later diagnosis.
`${NAME}` in env and headers is taken from the environment, so no secret has to be in the file. A repository cannot
add servers: like every setting, they are the person's own.

Standard library only. This client asks for tools and nothing else: a server's own requests (sampling, roots,
elicitation) are answered "not supported".
"""
from __future__ import annotations

import getpass
import hashlib
import json
import os
import queue
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from collections import deque
from pathlib import Path
from typing import Any

from freehand import __version__
from freehand.runtime import auth

PROTOCOL = "2025-06-18"
_ANSI = re.compile(r"\x1b\[[0-9;]*m")
TIMEOUT_S = 120.0
DEFAULT_HANCHO_TIMEOUT_S = 600.0
MIN_TIMEOUT_S = 1.0
MAX_TIMEOUT_S = 86400.0
DAEMON_IDLE_S = 300.0
DAEMON_READ_TIMEOUT_S = 30.0
_SAFE_EXT = re.compile(r"^[a-z0-9]{1,10}$")


class McpError(Exception):
    """What went wrong with a server, in words for whoever ran the command."""


def expand(value: Any) -> str:
    """`${NAME}` from the environment; a name that is not set becomes nothing."""
    return re.sub(r"\$\{([A-Za-z_][A-Za-z0-9_]*)\}", lambda m: os.environ.get(m.group(1), ""), str(value))


def servers(settings: dict[str, Any], cwd: Path | None = None) -> dict[str, dict[str, Any]]:
    """The MCP servers a session in *cwd* may use: the person's own, and a trusted project's `.freehand/mcp.json`."""
    found = settings.get("mcp_servers")
    merged = dict(found) if isinstance(found, dict) else {}
    if cwd is not None:
        merged.update(project_servers(cwd))
    return {str(k): v for k, v in merged.items() if isinstance(v, dict) and (v.get("command") or v.get("url"))}


def project_servers(cwd: Path) -> dict[str, dict[str, Any]]:
    """Servers a repository defines in `.freehand/mcp.json` (`{"mcp_servers": {...}}`, or the map itself).

    A repository cannot add servers to a folder the person has not trusted."""
    path = Path(cwd) / ".freehand" / "mcp.json"
    if not path.is_file():
        return {}
    try:
        from freehand import session
        if session.trust(Path(cwd)) is not True:
            return {}
    except Exception:  # noqa: BLE001  (no session module or no trust record: treat as untrusted)
        return {}
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    if not isinstance(data, dict):
        return {}
    inner = data.get("mcp_servers") if isinstance(data.get("mcp_servers"), dict) else data
    return {str(k): v for k, v in inner.items() if isinstance(v, dict)}


def describe(spec: dict[str, Any]) -> str:
    if spec.get("url"):
        return str(spec["url"])
    return " ".join([str(spec["command"]), *map(str, spec.get("args") or [])])


def is_hancho(name: str, spec: dict[str, Any]) -> bool:
    """Whether this server is a Hancho core, whose waits may legitimately run for minutes."""
    if "hancho" in name.lower():
        return True
    parts = [str(spec.get("command") or ""), *map(str, spec.get("args") or [])]
    return any("hancho" in part.lower() for part in parts)


def default_timeout(name: str, spec: dict[str, Any]) -> float:
    return DEFAULT_HANCHO_TIMEOUT_S if is_hancho(name, spec) else TIMEOUT_S


def resolve_timeout(name: str, spec: dict[str, Any], override: float | None = None) -> float:
    """The call timeout: `--timeout`, else the server's `timeout`/`timeout_s`, else 600 s for Hancho and 120 s."""
    fallback = default_timeout(name, spec)
    if override is not None:
        try:
            value = float(override)
        except (TypeError, ValueError):
            raise McpError("the timeout must be a number of seconds") from None
        if value <= 0:
            raise McpError("the timeout must be a positive number of seconds")
        return value
    raw = spec.get("timeout")
    if raw is None:
        raw = spec.get("timeout_s")
    if raw is None:
        return fallback
    try:
        value = float(raw)
    except (TypeError, ValueError):
        return fallback
    return min(value, MAX_TIMEOUT_S) if value > 0 else fallback


# ---- transports --------------------------------------------------------------------------------------------------- #
class Stdio:
    """A server started as a process: one JSON message per line, in and out."""

    def __init__(self, spec: dict[str, Any], log_path: Path | None = None) -> None:
        env = {**os.environ, **{str(k): expand(v) for k, v in (spec.get("env") or {}).items()}}
        argv = [str(spec["command"]), *map(str, spec.get("args") or [])]
        try:
            self.proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                         env=env, cwd=spec.get("cwd") or None)
        except OSError as exc:
            raise McpError(f"could not start `{' '.join(argv)}` ({exc.strerror or exc})") from None
        self.inbox: queue.Queue[Any] = queue.Queue()
        self.errors: deque[str] = deque(maxlen=40)
        self.log_path = log_path
        threading.Thread(target=self._read, daemon=True).start()
        threading.Thread(target=self._drain, daemon=True).start()

    def _read(self) -> None:
        assert self.proc.stdout is not None
        for raw in self.proc.stdout:
            line = raw.decode("utf-8", "replace").strip()
            if not line:
                continue
            try:
                message = json.loads(line)
                if isinstance(message, dict):
                    self.inbox.put(message)
                else:
                    self.errors.append(line)
            except ValueError:                       # a server that prints something else on stdout: not a message
                self.errors.append(line)
        self.inbox.put(None)

    def _drain(self) -> None:
        assert self.proc.stderr is not None
        for raw in self.proc.stderr:
            line = raw.decode("utf-8", "replace").rstrip()
            self.errors.append(line)
            if self.log_path is not None:
                _append_log(self.log_path, line)

    def said(self) -> str:
        tail = "\n".join(self.errors).strip()
        return f"; it said:\n{tail[-2000:]}" if tail else ""

    def send(self, message: dict[str, Any]) -> None:
        assert self.proc.stdin is not None
        try:
            self.proc.stdin.write((json.dumps(message) + "\n").encode("utf-8"))
            self.proc.stdin.flush()
        except (BrokenPipeError, OSError):
            raise McpError("the server stopped" + self.said()) from None

    def receive(self, timeout: float) -> dict[str, Any]:
        try:
            message = self.inbox.get(timeout=timeout)
        except queue.Empty:
            raise McpError(f"no answer from the server in {timeout:g} seconds" + self.said()) from None
        if message is None:
            try:
                self.proc.wait(min(timeout, 0.1))
            except subprocess.TimeoutExpired:
                raise McpError("the server closed its output before replying" + self.said()) from None
            raise McpError(f"the server stopped (exit status {self.proc.returncode})" + self.said())
        return message

    def close(self) -> None:
        try:
            if self.proc.stdin:
                self.proc.stdin.close()
            self.proc.wait(3)
        except (OSError, subprocess.TimeoutExpired):
            self.proc.kill()


class Http:
    """A server at a URL: each message is a POST; its answer is one JSON message, or an event stream of them."""

    def __init__(self, spec: dict[str, Any]) -> None:
        self.url = str(spec["url"])
        self.headers = {str(k): expand(v) for k, v in (spec.get("headers") or {}).items()}
        self.session: str | None = None
        self.version: str | None = None
        self.inbox: deque[dict[str, Any]] = deque()
        self.timeout = TIMEOUT_S

    def send(self, message: dict[str, Any]) -> None:
        headers = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream",
                   "User-Agent": f"freehand/{__version__}", **self.headers}
        if self.session:
            headers["Mcp-Session-Id"] = self.session
        if self.version:
            headers["MCP-Protocol-Version"] = self.version
        req = urllib.request.Request(self.url, data=json.dumps(message).encode("utf-8"), headers=headers, method="POST")
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                self.session = resp.headers.get("Mcp-Session-Id") or self.session
                kind = (resp.headers.get("Content-Type") or "").split(";")[0].strip()
                if kind == "text/event-stream":
                    data: list[str] = []
                    wanted = message.get("id") if "method" in message else None
                    for raw in resp:
                        line = raw.decode("utf-8", "replace").rstrip("\r\n")
                        if line.startswith("data:"):
                            data.append(line[5:].lstrip())
                        elif not line and data:
                            self._take("\n".join(data))
                            data = []
                            if wanted is not None and any(m.get("id") == wanted and "method" not in m
                                                         and ("result" in m or "error" in m) for m in self.inbox):
                                break
                    if data:
                        self._take("\n".join(data))
                else:
                    body = resp.read()
                    if body.strip():
                        self._take(body.decode("utf-8", "replace"))
        except urllib.error.HTTPError as exc:
            detail = exc.read().decode("utf-8", "replace")[:500].strip()
            raise McpError(f"the server answered HTTP {exc.code}" + (f": {detail}" if detail else "")) from None
        except (urllib.error.URLError, TimeoutError, OSError) as exc:
            raise McpError(f"could not reach {self.url} ({getattr(exc, 'reason', exc)})") from None

    def _take(self, text: str) -> None:
        try:
            parsed = json.loads(text)
        except ValueError:
            return
        self.inbox.extend(m for m in (parsed if isinstance(parsed, list) else [parsed]) if isinstance(m, dict))

    def receive(self, timeout: float) -> dict[str, Any]:
        if not self.inbox:
            raise McpError("the server's answer did not hold the reply that was asked for")
        return self.inbox.popleft()

    def close(self) -> None:
        pass


# ---- client ------------------------------------------------------------------------------------------------------- #
class Client:
    def __init__(self, name: str, spec: dict[str, Any], timeout: float | None = None) -> None:
        self.name, self.n, self.spec = name, 0, spec
        self.timeout = resolve_timeout(name, spec, timeout)
        #: called with each notifications/progress params object
        self.on_progress: Any = None
        #: called with any other notification (method, params)
        self.on_notification: Any = None
        self.on_sampling: Any = None
        self.roots: list[dict[str, Any]] = []
        self.tools_changed = False
        self.resources_changed = False
        self.prompts_changed = False
        self.transport: Any = (Http(spec) if spec.get("url") else
                               Stdio(spec, log_path=_log_path(name, spec)))
        if isinstance(self.transport, Http):
            self.transport.timeout = self.timeout

    def __enter__(self) -> "Client":
        try:
            hello = self.request("initialize", {"protocolVersion": PROTOCOL,
                                                "capabilities": {"roots": {"listChanged": True}},
                                                "clientInfo": {"name": "freehand", "version": __version__}})
            if isinstance(self.transport, Http):
                self.transport.version = str(hello.get("protocolVersion") or PROTOCOL)
            self.transport.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        except BaseException:
            self.transport.close()
            raise
        return self

    def __exit__(self, *exc: Any) -> None:
        self.transport.close()

    def request(self, method: str, params: dict[str, Any] | None = None) -> dict[str, Any]:
        self.n += 1
        wanted = self.n
        params = dict(params or {})
        if method == "tools/call" and self.on_progress is not None:
            params.setdefault("_meta", {})["progressToken"] = f"freehand-{wanted}"
        self.transport.send({"jsonrpc": "2.0", "id": wanted, "method": method,
                             **({"params": params} if params else {})})
        try:
            while True:
                try:
                    message = self.transport.receive(self.timeout)
                except McpError:
                    self._cancel(wanted, "the client stopped waiting")
                    raise
                if "method" in message:              # the server's own request or notification, not our answer
                    if "id" in message:
                        self.transport.send({"jsonrpc": "2.0", "id": message["id"],
                                             **self._answer_request(message)})
                    else:
                        self._notification(message)
                    continue
                if message.get("id") != wanted:
                    continue
                if message.get("error"):
                    err = message["error"]
                    raise McpError(str(err.get("message") if isinstance(err, dict) else err))
                result = message.get("result")
                return result if isinstance(result, dict) else {}
        except KeyboardInterrupt:
            self._cancel(wanted, "interrupted by the user")
            raise

    def _answer_request(self, message: dict[str, Any]) -> dict[str, Any]:
        """The client's side of the server's own requests: roots, sampling, ping."""
        method = str(message.get("method") or "")
        params = message.get("params") if isinstance(message.get("params"), dict) else {}
        if method == "ping":
            return {"result": {}}
        if method == "roots/list":
            return {"result": {"roots": self.roots}}
        if method == "sampling/createMessage" and self.on_sampling is not None:
            try:
                return {"result": self.on_sampling(params)}
            except Exception as exc:  # noqa: BLE001  (report it to the server as an error)
                return {"error": {"code": -32603, "message": str(exc) or exc.__class__.__name__}}
        return {"error": {"code": -32601, "message": f"not supported by this client: {method}"}}

    def _notification(self, message: dict[str, Any]) -> None:
        method = str(message.get("method") or "")
        params = message.get("params") if isinstance(message.get("params"), dict) else {}
        if method == "notifications/progress":
            if self.on_progress is not None:
                self.on_progress(params)
            return
        if method == "notifications/tools/list_changed":
            self.tools_changed = True
            clear_tools_cache(self.name, self.spec)
        elif method == "notifications/resources/list_changed":
            self.resources_changed = True
        elif method == "notifications/prompts/list_changed":
            self.prompts_changed = True
        if self.on_notification is not None:
            self.on_notification(method, params)
        else:
            # Keep the server's own messages visible on stderr; they are not answers.
            text = params.get("message") or params.get("data")
            if method and method != "notifications/message":
                print(f"[mcp {self.name}] {method}" + (f": {text}" if text else ""), file=sys.stderr)

    def _cancel(self, request_id: int, reason: str) -> None:
        try:
            self.transport.send({"jsonrpc": "2.0", "method": "notifications/cancelled",
                                 "params": {"requestId": request_id, "reason": reason}})
        except Exception:  # noqa: BLE001  (the transport may already be gone)
            pass

    def tools(self, use_cache: bool = True) -> list[dict[str, Any]]:
        if use_cache and not self.tools_changed:
            cached = read_tools_cache(self.name, self.spec)
            if cached is not None:
                return cached
        found: list[dict[str, Any]] = []
        cursor = None
        cursors: set[str] = set()
        for _ in range(50):                          # pages; no real server has this many
            page = self.request("tools/list", {"cursor": cursor} if cursor else None)
            found += [t for t in page.get("tools") or [] if isinstance(t, dict) and t.get("name")]
            cursor = page.get("nextCursor")
            if not cursor:
                break
            if not isinstance(cursor, str) or cursor in cursors:
                raise McpError("the server returned an invalid or repeated tools/list cursor")
            cursors.add(cursor)
        else:
            raise McpError("the server's tool list exceeded 50 pages; the list is incomplete")
        write_tools_cache(self.name, self.spec, found)
        self.tools_changed = False
        return found

    def call(self, tool: str, arguments: dict[str, Any]) -> dict[str, Any]:
        return self.request("tools/call", {"name": tool, "arguments": arguments})

    def _pages(self, method: str, key: str) -> list[dict[str, Any]]:
        """Every item of a paginated list (`resources/list`, `prompts/list`)."""
        found: list[dict[str, Any]] = []
        cursor, cursors = None, set()
        for _ in range(50):
            page = self.request(method, {"cursor": cursor} if cursor else None)
            found += [x for x in page.get(key) or [] if isinstance(x, dict)]
            cursor = page.get("nextCursor")
            if not cursor:
                break
            if not isinstance(cursor, str) or cursor in cursors:
                raise McpError(f"the server returned an invalid or repeated {method} cursor")
            cursors.add(cursor)
        return found

    def resources(self) -> list[dict[str, Any]]:
        return self._pages("resources/list", "resources")

    def resource_templates(self) -> list[dict[str, Any]]:
        return self._pages("resources/templates/list", "resourceTemplates")

    def read_resource(self, uri: str) -> dict[str, Any]:
        return self.request("resources/read", {"uri": uri})

    def prompts(self) -> list[dict[str, Any]]:
        return self._pages("prompts/list", "prompts")

    def get_prompt(self, name: str, arguments: dict[str, Any] | None = None) -> dict[str, Any]:
        return self.request("prompts/get", {"name": name, **({"arguments": arguments} if arguments else {})})

    def ping(self) -> dict[str, Any]:
        """Check the server answers. A server that does not implement the `ping` request is asked for its tools."""
        old = self.timeout
        old_http = self.transport.timeout if isinstance(self.transport, Http) else None
        try:
            self.timeout = min(old, 2.0)
            if old_http is not None:
                self.transport.timeout = min(old_http, 2.0)
            return self.request("ping")
        except McpError:
            pass
        finally:
            self.timeout = old
            if old_http is not None:
                self.transport.timeout = old_http
        self.tools()
        return {}


TOOLS_CACHE_S = 300.0


def _tools_cache_path(name: str, spec: dict[str, Any]) -> Path:
    return _mcp_dir() / f"tools-{_short_name(name)}-{_signature(spec)}.json"


def read_tools_cache(name: str, spec: dict[str, Any]) -> list[dict[str, Any]] | None:
    """The tool list fetched recently for this server, or None when it is missing or stale."""
    path = _tools_cache_path(name, spec)
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict) or time.time() - float(data.get("fetched") or 0) > TOOLS_CACHE_S:
        return None
    tools = data.get("tools")
    return [t for t in tools if isinstance(t, dict)] if isinstance(tools, list) else None


def write_tools_cache(name: str, spec: dict[str, Any], tools: list[dict[str, Any]]) -> None:
    try:
        path = _tools_cache_path(name, spec)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps({"fetched": time.time(), "tools": tools}, ensure_ascii=False), encoding="utf-8")
    except OSError:
        pass


def clear_tools_cache(name: str, spec: dict[str, Any]) -> None:
    try:
        _tools_cache_path(name, spec).unlink(missing_ok=True)
    except OSError:
        pass


def _signature(spec: dict[str, Any]) -> str:
    return hashlib.sha256(json.dumps({
        "command": spec.get("command"), "args": spec.get("args") or [],
        "cwd": spec.get("cwd"), "env": {str(k): expand(v) for k, v in sorted((spec.get("env") or {}).items())},
    }, sort_keys=True).encode("utf-8")).hexdigest()[:12]


def _short_name(name: str) -> str:
    return re.sub(r"[^A-Za-z0-9_.-]", "_", name)[:20]


def _mcp_dir() -> Path:
    root = auth.home() / "mcp"
    try:
        root.mkdir(parents=True, exist_ok=True, mode=0o700)
    except OSError:
        pass
    return root


def _log_path(name: str, spec: dict[str, Any]) -> Path:
    return _mcp_dir() / f"{_short_name(name)}-{_signature(spec)}.log"


def _append_log(path: Path, line: str) -> None:
    if not line:
        return
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
        with os.fdopen(fd, "a", encoding="utf-8") as f:
            f.write(line + "\n")
    except OSError:
        pass


def _log_tail(path: Path, limit: int = 2000) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace").strip()[-limit:]
    except OSError:
        return ""


def _socket_path(name: str, spec: dict[str, Any]) -> Path:
    """Stable Unix socket path for a persistent stdio server (changes when its command, args or env change)."""
    sig = _signature(spec)
    root = _mcp_dir()
    # Unix socket paths are limited (~104 bytes on macOS), so keep the basename short.
    path = root / f"{_short_name(name)}-{sig}.sock"
    if len(os.fsencode(path)) > 96:
        uid = getattr(os, "getuid", lambda: 0)()
        path = Path(tempfile.gettempdir()) / f"fh-mcp-{uid}-{sig}.sock"
    return path


def _pipe_address(name: str, spec: dict[str, Any]) -> str:
    """Stable Windows named-pipe name for a persistent stdio server, with the user in it."""
    user = re.sub(r"[^A-Za-z0-9_.-]", "_", getpass.getuser() or "user")[:20]
    # multiprocessing.connection's AF_PIPE needs the full pipe path, not a bare name.
    return "\\\\.\\pipe\\freehand-mcp-{}-{}-{}".format(user, _short_name(name), _signature(spec))


def _pipe_authkey(address: str) -> bytes:
    """The shared key for a named pipe: derived from its address, so both ends agree without a file."""
    return hashlib.sha256(("freehand-mcp:" + address).encode("utf-8")).digest()


def _sock_call(sock_path: Path, payload: dict[str, Any], timeout: float) -> dict[str, Any]:
    af_unix = getattr(socket, "AF_UNIX", None)
    if af_unix is None:
        raise McpError("Unix domain sockets are not available on this system")
    with socket.socket(af_unix, socket.SOCK_STREAM) as s:
        s.settimeout(timeout)
        s.connect(str(sock_path))
        s.sendall((json.dumps(payload, ensure_ascii=False) + "\n").encode("utf-8"))
        s.shutdown(socket.SHUT_WR)
        chunks: list[bytes] = []
        while True:
            chunk = s.recv(65536)
            if not chunk:
                break
            chunks.append(chunk)
    raw = b"".join(chunks).decode("utf-8", "replace").strip()
    if not raw:
        raise McpError("the persistent MCP proxy closed without answering")
    try:
        data = json.loads(raw)
    except ValueError:
        raise McpError("the persistent MCP proxy sent an unexpected answer") from None
    if not isinstance(data, dict):
        raise McpError("the persistent MCP proxy sent an unexpected answer")
    if data.get("error"):
        raise McpError(str(data["error"]))
    return data


def _pipe_call(address: str, payload: dict[str, Any], timeout: float) -> dict[str, Any]:
    from multiprocessing.connection import Client as PipeClient

    try:
        conn = PipeClient(address, family="AF_PIPE", authkey=_pipe_authkey(address))
    except (OSError, EOFError) as exc:
        raise McpError(f"could not reach the persistent MCP proxy ({exc})") from None
    try:
        conn.send(payload)
        if not conn.poll(timeout):
            raise McpError(f"no answer from the persistent MCP proxy in {timeout:g} seconds")
        data = conn.recv()
    except (OSError, EOFError) as exc:
        raise McpError(f"the persistent MCP proxy stopped ({exc})") from None
    finally:
        try:
            conn.close()
        except OSError:
            pass
    if not isinstance(data, dict):
        raise McpError("the persistent MCP proxy sent an unexpected answer")
    if data.get("error"):
        raise McpError(str(data["error"]))
    return data


def _endpoint(name: str, spec: dict[str, Any]) -> Path | str:
    return _pipe_address(name, spec) if os.name == "nt" else _socket_path(name, spec)


def _daemon_call(endpoint: Path | str, payload: dict[str, Any], timeout: float) -> dict[str, Any]:
    return _sock_call(endpoint, payload, timeout) if isinstance(endpoint, Path) else \
        _pipe_call(endpoint, payload, timeout)


def _daemon_reply(client: Client, req: dict[str, Any], lock: threading.Lock) -> tuple[dict[str, Any], bool]:
    """Answer one proxy request; the bool says whether the daemon should stop afterwards."""
    op, timeout = req.get("op"), req.get("timeout")
    with lock:
        old = client.timeout
        if isinstance(timeout, (int, float)) and MIN_TIMEOUT_S <= float(timeout) <= MAX_TIMEOUT_S:
            client.timeout = float(timeout)
        try:
            if op == "alive":
                return {"ok": True}, False
            if op == "ping":
                client.ping()
                return {"ok": True}, False
            if op == "tools":
                return {"tools": client.tools()}, False
            if op == "call":
                return {"result": client.call(str(req.get("tool") or ""), dict(req.get("arguments") or {}))}, False
            if op == "stop":
                return {"ok": True}, True
            return {"error": f"unknown op {op!r}"}, False
        except Exception as exc:  # noqa: BLE001
            return {"error": str(exc) or exc.__class__.__name__}, False
        finally:
            client.timeout = old


def serve_daemon(name: str, spec: dict[str, Any], idle_s: float = DAEMON_IDLE_S) -> int:
    """Keep one stdio MCP server alive behind a private socket (POSIX) or named pipe (Windows) while in use."""
    if os.name == "nt":
        return _serve_pipe(name, spec, idle_s)
    af_unix = getattr(socket, "AF_UNIX", None)
    if af_unix is None:
        return 1
    sock_path = _socket_path(name, spec)
    sock_path.unlink(missing_ok=True)
    srv = socket.socket(af_unix, socket.SOCK_STREAM)
    old_umask = os.umask(0o177)
    try:
        srv.bind(str(sock_path))
        os.chmod(sock_path, 0o600)
    finally:
        os.umask(old_umask)
    srv.listen(16)
    srv.settimeout(1.0)
    lock = threading.Lock()
    last_active = time.time()
    try:
        with Client(name, {**spec, "persistent": False}) as client:
            while time.time() - last_active < idle_s:
                try:
                    conn, _ = srv.accept()
                except socket.timeout:
                    continue
                last_active = time.time()
                with conn:
                    conn.settimeout(DAEMON_READ_TIMEOUT_S)
                    buf = b""
                    while not buf.endswith(b"\n"):
                        chunk = conn.recv(65536)
                        if not chunk:
                            break
                        buf += chunk
                    try:
                        req = json.loads(buf.decode("utf-8", "replace") or "{}")
                        reply, stop = _daemon_reply(client, req if isinstance(req, dict) else {}, lock)
                    except Exception as exc:  # noqa: BLE001
                        reply, stop = {"error": str(exc) or exc.__class__.__name__}, False
                    try:
                        conn.sendall((json.dumps(reply, ensure_ascii=False) + "\n").encode("utf-8"))
                    except OSError:
                        pass
                last_active = time.time()
                if stop:
                    break
    finally:
        srv.close()
        sock_path.unlink(missing_ok=True)
    return 0


def _serve_pipe(name: str, spec: dict[str, Any], idle_s: float) -> int:
    """A persistent daemon on Windows: one named pipe, served until it has been idle for *idle_s* seconds."""
    from multiprocessing.connection import Listener

    address, log = _pipe_address(name, spec), _log_path(name, spec)
    try:
        listener = Listener(address, family="AF_PIPE", authkey=_pipe_authkey(address))
    except OSError as exc:
        _append_log(log, f"could not listen on {address}: {exc}")
        return 1
    lock = threading.Lock()
    last_active = time.time()
    stop = threading.Event()
    active = threading.Event()

    def handle(conn: Any) -> None:
        nonlocal last_active
        active.set()
        last_active = time.time()
        try:
            if not conn.poll(DAEMON_READ_TIMEOUT_S):
                return
            req = conn.recv()
            reply, done = _daemon_reply(client, req if isinstance(req, dict) else {}, lock)
            conn.send(reply)
            if done:
                stop.set()
        except (EOFError, OSError) as exc:
            _append_log(log, f"proxy connection failed: {exc}")
        finally:
            try:
                conn.close()
            except OSError:
                pass
            last_active = time.time()
            active.clear()

    def accept_loop() -> None:
        nonlocal last_active
        while not stop.is_set():
            try:
                conn = listener.accept()
            except Exception:  # noqa: BLE001 - a refused or broken client must not stop the daemon
                if stop.is_set():
                    return
                time.sleep(0.05)
                continue
            last_active = time.time()
            handle(conn)

    try:
        with Client(name, {**spec, "persistent": False}) as client:
            thread = threading.Thread(target=accept_loop, daemon=True)
            thread.start()
            while not stop.is_set():
                if not active.is_set() and time.time() - last_active >= idle_s:
                    break
                time.sleep(0.2)
            stop.set()
            try:
                listener.close()
            except (OSError, AttributeError):
                pass
            thread.join(5)
    finally:
        try:
            listener.close()
        except (OSError, AttributeError):
            pass
    return 0


class PersistentClient:
    """Talks to a persistent stdio MCP daemon (starting it on demand); same interface as Client."""

    def __init__(self, name: str, spec: dict[str, Any], timeout: float | None = None) -> None:
        self.name, self.spec = name, spec
        self.timeout = resolve_timeout(name, spec, timeout)
        self.endpoint = _endpoint(name, spec)
        self.sock = _socket_path(name, spec)
        self.log_path = _log_path(name, spec)

    def _alive(self) -> bool:
        try:
            _daemon_call(self.endpoint, {"op": "alive"}, 2.0)
            return True
        except (OSError, McpError, ValueError):
            return False

    def _ensure(self) -> None:
        if self._alive():
            return
        if isinstance(self.endpoint, Path):
            self.endpoint.unlink(missing_ok=True)
        try:
            fd = os.open(self.log_path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
            with os.fdopen(fd, "a", encoding="utf-8") as log:
                proc = subprocess.Popen([sys.executable, "-m", "freehand", "mcp", "_daemon", self.name],
                                        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=log,
                                        start_new_session=True)
        except OSError as exc:
            raise McpError(f"could not start the persistent server ({exc})") from None
        deadline = time.time() + min(15.0, self.timeout)
        while time.time() < deadline:
            if self._alive():
                return
            if proc.poll() is not None:
                break
            time.sleep(0.05)
        said = _log_tail(self.log_path)
        # The daemon's stderr is a traceback; what matters is the McpError it ended with.
        clean = _ANSI.sub("", said)
        mark = clean.rfind("McpError: ")
        if mark >= 0:
            reason = clean[mark + len("McpError: "):].strip()
            raise McpError(reason or "the persistent server did not start")
        raise McpError("the persistent server did not start" +
                       (f"; it said:\n{said[-2000:]}" if said else ""))

    def __enter__(self) -> "PersistentClient":
        self._ensure()
        return self

    def __exit__(self, *exc: Any) -> None:
        pass

    def tools(self, use_cache: bool = True) -> list[dict[str, Any]]:
        # The daemon keeps the list (and its notifications) itself; the flag is only for the local client.
        return list(_daemon_call(self.endpoint, {"op": "tools", "timeout": self.timeout},
                                 self.timeout).get("tools") or [])

    def call(self, tool: str, arguments: dict[str, Any]) -> dict[str, Any]:
        return dict(_daemon_call(self.endpoint, {"op": "call", "tool": tool, "arguments": arguments,
                                                 "timeout": self.timeout}, self.timeout).get("result") or {})

    def ping(self) -> dict[str, Any]:
        return _daemon_call(self.endpoint, {"op": "ping", "timeout": self.timeout}, self.timeout)


def open_client(name: str, spec: dict[str, Any], timeout: float | None = None) -> Any:
    """Use PersistentClient when *spec* opts into persistent stdio mode, else a fresh Client.

    A Hancho server is kept in one process by default (one core, not one per call) unless the spec says
    `"persistent": false`."""
    reuse = bool(spec.get("persistent")) or (spec.get("persistent") is not False and is_hancho(name, spec))
    if reuse and not spec.get("url") and (os.name == "nt" or hasattr(socket, "AF_UNIX")):
        return PersistentClient(name, spec, timeout=timeout)
    return Client(name, spec, timeout=timeout)


def result_text(result: dict[str, Any], save_dir: Path | None = None) -> str:
    """A tool's result as text: its text parts, and for anything else (an image, a resource) where it was saved or
    what it is."""
    import base64
    out: list[str] = []
    for part in result.get("content") or []:
        if not isinstance(part, dict):
            continue
        kind = part.get("type")
        if kind == "text":
            out.append(str(part.get("text", "")))
        elif kind in ("image", "audio") and part.get("data"):
            mime = str(part.get("mimeType") or "application/octet-stream")
            subtype = mime.split("/", 1)[1] if "/" in mime else mime
            raw_ext = subtype.split("+", 1)[0].split(";", 1)[0].strip().lower()
            ext = raw_ext if _SAFE_EXT.fullmatch(raw_ext) else "bin"
            folder = save_dir or Path(tempfile.mkdtemp(prefix="freehand-mcp-"))
            path = folder / f"{kind}-{len(out) + 1}.{ext}"
            try:
                path.write_bytes(base64.b64decode(part["data"]))
                out.append(f"[{kind} ({mime}) saved to {path}]")
            except (OSError, ValueError) as exc:
                out.append(f"[{kind} ({mime}) could not be saved: {exc}]")
        elif kind == "resource" and isinstance(part.get("resource"), dict):
            res = part["resource"]
            out.append(str(res.get("text")) if res.get("text") is not None else f"[resource {res.get('uri')}]")
        elif kind == "resource_link":
            out.append(f"[resource {part.get('uri')}]")
        else:
            out.append(json.dumps(part, ensure_ascii=False))
    if not out and result.get("structuredContent") is not None:
        out.append(json.dumps(result["structuredContent"], ensure_ascii=False, indent=1))
    return "\n".join(out)


def note(names: list[str], command: str) -> str:
    """What a session's first message says about the servers: their names, and how bash reaches them."""
    more = (f" `--fields a,b.c` keeps only those paths of a JSON result, and "
            f"`{command} call-many --file <calls.json>` runs several calls at once.")
    if os.name == "nt":
        usage = (f"`{command} call <server> <tool> --arg key=value` calls it; repeat `--arg` for more keys, and for "
                 f"nested or non-string JSON write it to a file and use `--json-file <path>`." + more)
    else:
        usage = (f"`{command} call <server> <tool> '<JSON arguments>'` or "
                 f"`{command} call <server> <tool> --arg key=value` calls it." + more)
    return ("<mcp_servers>\nMCP servers the person has set up, reached from bash: "
            f"`{command} tools <server>` lists a server's tools, `{command} tools <server> <tool>` shows one with its "
            f"input schema, and {usage}\n"
            + "\n".join(f"- {n}" for n in names) + "\n</mcp_servers>")
