"""JSON-RPC client over the qrenderdoc QLocalSocket bridge.

This is the thin transport layer used by every tool in `server.py`. It:

  - discovers the live bridge socket under `$TMPDIR` (Qt uses
    `QDir::tempPath()`; on macOS that is NOT `/tmp`)
  - frames messages LSP-style (`Content-Length: N\r\n\r\n<json>`)
  - exposes a single blocking `call(method, params)` returning the
    bridge's `result` dict, or raising `BridgeError` on the JSON-RPC
    `error` envelope

Connections are lazy and survive across calls; a `BridgeError` from a
broken pipe will mark the client dirty and force a reconnect on the
next call.
"""

from __future__ import annotations

import glob
import json
import socket
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

SOCKET_PREFIX = "renderdoc-mcp-bridge"
_HEADER_SEP = b"\r\n\r\n"


class BridgeError(RuntimeError):
    """Raised when the bridge returns a JSON-RPC error envelope."""

    def __init__(self, code: int, message: str, data: Any = None):
        super().__init__(f"bridge error {code}: {message}")
        self.code = code
        self.bridge_message = message
        self.data = data


class BridgeClient:
    """Connects to the qrenderdoc bridge socket and issues JSON-RPC calls."""

    def __init__(self, socket_path: str | None = None):
        self._explicit_path = socket_path
        self._sock: socket.socket | None = None
        self._buf = b""
        self._next_id = 1
        self._lock = threading.Lock()    # serialise calls; FastMCP may invoke from threads

    # ------------------------------------------------------------------
    # discovery / connection

    @staticmethod
    def discover_socket(wait_seconds: float = 0.0) -> Path:
        """Return the newest connectable bridge socket; optionally wait for one to appear."""
        tmpdir = Path(tempfile.gettempdir())
        pattern = str(tmpdir / f"{SOCKET_PREFIX}-*")
        deadline = time.time() + max(0.0, wait_seconds)
        last_err: Exception | None = None
        while True:
            candidates = sorted(
                glob.glob(pattern),
                key=lambda p: Path(p).stat().st_mtime,
                reverse=True,
            )
            for cand in candidates:
                try:
                    probe = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    probe.settimeout(1.0)
                    probe.connect(cand)
                    probe.close()
                    return Path(cand)
                except OSError as e:
                    last_err = e
            if time.time() >= deadline:
                break
            time.sleep(0.2)
        hint = (
            f" (last connect error: {last_err})" if last_err else ""
        )
        raise BridgeError(
            -32000,
            f"no live bridge socket under {tmpdir}.{hint} "
            "Did you start qrenderdoc with `d-renderdoc start --mcp-bridge`?",
        )

    def _ensure_connected(self) -> None:
        if self._sock is not None:
            return
        path = self._explicit_path or str(self.discover_socket())
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(30.0)    # large enough for slow remote-replay queries
        s.connect(path)
        self._sock = s
        self._buf = b""

    def _drop(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
        self._sock = None
        self._buf = b""

    def close(self) -> None:
        with self._lock:
            self._drop()

    # ------------------------------------------------------------------
    # protocol

    def call(
        self,
        method: str,
        params: dict | None = None,
        timeout: float | None = None,
    ) -> dict:
        """Call a bridge RPC. `timeout` (seconds) overrides the default 30s
        socket timeout for this single call - use it for commands that
        genuinely take minutes (full-frame overview, mass scans). Pass `0`
        or a negative value to disable the timeout entirely.
        """
        with self._lock:
            try:
                return self._call_locked(method, params, timeout)
            except (OSError, ConnectionResetError):
                # Stale connection (qrenderdoc closed). Reconnect once and retry.
                self._drop()
                return self._call_locked(method, params, timeout)

    def _call_locked(
        self,
        method: str,
        params: dict | None,
        timeout: float | None = None,
    ) -> dict:
        self._ensure_connected()
        assert self._sock is not None
        prev_timeout = self._sock.gettimeout()
        if timeout is not None:
            # `None` means "blocking forever"; we map any non-positive value
            # to that to make "no timeout" easy to express from Python tools.
            self._sock.settimeout(timeout if timeout > 0 else None)
        try:
            return self._do_rpc(method, params)
        finally:
            if timeout is not None:
                self._sock.settimeout(prev_timeout)

    def _do_rpc(self, method: str, params: dict | None) -> dict:
        assert self._sock is not None

        rid = self._next_id
        self._next_id += 1
        req = {
            "jsonrpc": "2.0",
            "id": rid,
            "method": method,
            "params": params or {},
        }
        body = json.dumps(req).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self._sock.sendall(frame)

        # header
        while _HEADER_SEP not in self._buf:
            chunk = self._sock.recv(8192)
            if not chunk:
                raise OSError("bridge closed connection while reading header")
            self._buf += chunk
        hdr, _, rest = self._buf.partition(_HEADER_SEP)
        self._buf = rest

        content_length = -1
        for line in hdr.split(b"\r\n"):
            key, _, val = line.partition(b":")
            if key.strip().lower() == b"content-length":
                content_length = int(val.strip())
        if content_length < 0:
            raise BridgeError(-32603, f"missing Content-Length: {hdr!r}")

        while len(self._buf) < content_length:
            chunk = self._sock.recv(8192)
            if not chunk:
                raise OSError("bridge closed connection while reading body")
            self._buf += chunk
        body = self._buf[:content_length]
        self._buf = self._buf[content_length:]

        resp = json.loads(body.decode("utf-8"))
        if resp.get("id") != rid:
            raise BridgeError(
                -32603, f"id mismatch: got {resp.get('id')}, expected {rid}"
            )
        if "error" in resp:
            err = resp["error"]
            raise BridgeError(err.get("code", -32603), err.get("message", "<unknown>"),
                              err.get("data"))
        return resp.get("result", {})
