"""Client for agentd, the on-target daemon (JSON lines over TCP)."""
from __future__ import annotations

import json
import os
import socket
import threading
import time

from . import analyzer, contracts, traceprinter
from .events import Trace, trace_from_incident


class AgentError(RuntimeError):
    pass


def default_target() -> tuple[str, int]:
    spec = os.environ.get("LIFELINE_TARGET", "127.0.0.1:7777")
    host, _, port = spec.rpartition(":")
    return (host or "127.0.0.1"), int(port or 7777)


class Agent:
    """Thread-safe, reconnecting connection to agentd."""

    def __init__(self, host: str | None = None, port: int | None = None, timeout: float = 10.0):
        dh, dp = default_target()
        self.host, self.port, self.timeout = host or dh, port or dp, timeout
        self._sock: socket.socket | None = None
        self._buf = b""
        self._lock = threading.Lock()

    @property
    def address(self) -> str:
        return f"{self.host}:{self.port}"

    def _connect(self) -> None:
        s = socket.create_connection((self.host, self.port), timeout=self.timeout)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self._sock, self._buf = s, b""

    def close(self) -> None:
        if self._sock:
            try:
                self._sock.close()
            finally:
                self._sock = None

    def request(self, op: str, **args) -> dict:
        msg = (json.dumps({"op": op, **args}) + "\n").encode()
        with self._lock:
            for attempt in (1, 2):
                try:
                    if self._sock is None:
                        self._connect()
                    self._sock.sendall(msg)
                    while b"\n" not in self._buf:
                        chunk = self._sock.recv(1 << 20)
                        if not chunk:
                            raise ConnectionError("agentd closed the connection")
                        self._buf += chunk
                    line, _, self._buf = self._buf.partition(b"\n")
                    break
                except (OSError, ConnectionError) as e:
                    self.close()
                    if attempt == 2:
                        raise AgentError(f"cannot reach agentd at {self.address}: {e}") from e
        resp = json.loads(line)
        if not resp.get("ok"):
            raise AgentError(resp.get("error", "request failed"))
        return resp

    # ------------------------------------------------------------ helpers

    def overview(self) -> dict:
        return self.request("overview")

    def incident_trace(self, incident_id: str) -> tuple[dict, Trace]:
        r = self.request("incident", id=incident_id)
        inc = r["incident"]
        return inc, trace_from_incident(inc, r["events"])

    def live_trace(self, window_ms: int = 600, kernel: bool | None = None) -> Trace:
        """A trace of the last window_ms. Kernel trace on QNX (if asked or
        auto), flight recorder otherwise."""
        ov = self.overview()
        names = {c["pid"]: c["name"] for c in ov["components"] if c["pid"]}
        prios = {c["pid"]: c["prio"] for c in ov["components"] if c["pid"]}
        if ov.get("guardian_pid"):
            names[ov["guardian_pid"]] = "guardian"
        want_kernel = (ov["platform"] == "qnx") if kernel is None else kernel
        if want_kernel:
            try:
                r = self.request("ktrace", ms=window_ms)
                tr, _ = traceprinter.parse(r["text"])
                for pid, n in names.items():
                    tr.names.setdefault(pid, n)
                tr.base_prio.update(prios)
                return tr
            except AgentError:
                if kernel:
                    raise
        r = self.request("flight", ms=window_ms)
        return trace_from_incident({"components": ov["components"]}, r["events"])

    def analyze_live(self, window_ms: int = 1000, kernel: bool | None = None,
                     contracts_path: str | None = None) -> analyzer.Analysis:
        tr = self.live_trace(window_ms, kernel)
        return analyzer.analyze(tr, contracts.load(contracts_path))

    def set(self, key: str, value: float) -> str:
        return self.request("set", key=key, value=value)["result"]

    def wait_settled(self, seconds: float = 1.5) -> None:
        """Let a restarted component come back and the loop settle."""
        time.sleep(seconds)
