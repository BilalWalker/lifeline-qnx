"""Live web dashboard: stdlib HTTP server + Server-Sent Events, no deps.

    lifeline dashboard [--host 127.0.0.1] [--port 8077]
"""
from __future__ import annotations

import json
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from importlib import resources
from urllib.parse import parse_qs, urlparse

from . import analyzer, contracts, report
from .agent import Agent, AgentError

ACTIONS = {
    "crash": lambda a, c: a.request("kill", comp=c or "doser")["result"],
    "hang": lambda a, c: a.request("hang", comp=c or "sensor")["result"],
    "restart": lambda a, c: a.request("restart", comp=c or "doser")["result"],
    "inversion": lambda a, c: a.set("fixed_priority", 1),
    "fix_inversion": lambda a, c: a.set("fixed_priority", 0),
    "occlusion": lambda a, c: a.set("sensor_occlusion", 1),
    "clear_occlusion": lambda a, c: a.set("sensor_occlusion", 0),
}


def make_handler(agent: Agent, k: contracts.Contracts):
    page = resources.files("lifeline").joinpath("web/index.html").read_bytes()

    class H(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *a):  # quiet
            pass

        def _send(self, code: int, body: bytes, ctype: str = "application/json") -> None:
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def _json(self, obj, code: int = 200) -> None:
            self._send(code, json.dumps(obj).encode())

        def do_GET(self):
            u = urlparse(self.path)
            q = {k_: v[0] for k_, v in parse_qs(u.query).items()}
            try:
                if u.path == "/":
                    return self._send(200, page, "text/html; charset=utf-8")
                if u.path == "/events":
                    return self._stream()
                if u.path == "/api/incidents":
                    incs = [i for i in agent.request("incidents")["incidents"] if i]
                    return self._json(sorted(incs, key=lambda i: i["id"], reverse=True))
                if u.path == "/api/investigate":
                    inc, tr = agent.incident_trace(q["id"])
                    an = analyzer.analyze(tr, k)
                    return self._json({"incident": inc, "analysis": an.to_dict(),
                                       "text": analyzer.render_text(an),
                                       "report": report.incident_markdown(inc, an)})
                if u.path == "/api/threads":
                    return self._json(agent.request("threads")["threads"])
                if u.path == "/api/logs":
                    return self._json(agent.request("logs", n=int(q.get("n", 80)))["lines"])
                return self._json({"error": "not found"}, 404)
            except (AgentError, KeyError) as e:
                return self._json({"error": str(e)}, 502)

        def do_POST(self):
            u = urlparse(self.path)
            n = int(self.headers.get("Content-Length") or 0)
            body = json.loads(self.rfile.read(n) or b"{}")
            if u.path != "/api/action" or body.get("action") not in ACTIONS:
                return self._json({"error": "unknown action"}, 400)
            try:
                return self._json({"result": ACTIONS[body["action"]](agent, body.get("comp"))})
            except AgentError as e:
                return self._json({"error": str(e)}, 502)

        def _stream(self):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            last_seq = -1
            try:
                while True:
                    try:
                        ov = agent.overview()
                        cy = agent.request("cycles", n=120 if last_seq < 0 else 60)["cycles"]
                        cy = [c for c in cy if c[0] > last_seq]
                        if cy:
                            last_seq = cy[-1][0]
                        msg = {"overview": ov, "cycles": cy}
                    except AgentError as e:
                        msg = {"error": str(e)}
                    self.wfile.write(f"data: {json.dumps(msg)}\n\n".encode())
                    self.wfile.flush()
                    time.sleep(0.25)
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass

    return H


def serve(host: str = "127.0.0.1", port: int = 8077, contracts_path: str | None = None) -> None:
    agent = Agent()
    srv = ThreadingHTTPServer((host, port), make_handler(agent, contracts.load(contracts_path)))
    srv.daemon_threads = True
    print(f"Lifeline dashboard on http://{host}:{port}  (target {agent.address})")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
