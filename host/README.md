# lifeline (host tools)

Host side of [Lifeline](../README.md): talks to `agentd` on a QNX 8.0 target
(or the Docker virtual target) over TCP.

```sh
pip install -e "host[mcp]"          # from the repo root; drop [mcp] if you only want the CLI
export LIFELINE_TARGET=192.168.122.50:7777   # default 127.0.0.1:7777

lifeline status                     # live overview
lifeline demo                       # the whole story, narrated
lifeline dashboard                  # http://127.0.0.1:8077
lifeline investigate INC-0001       # root cause of an incident
lifeline check capture.jsonl        # CI gate: exit 1 if a timing contract fails
lifeline mcp                        # MCP server for Claude and other AI clients
```

| Module | What it does |
|---|---|
| `analyzer.py` | Rebuilds dose cycles and MsgSend chains from a trace, finds who held the CPU, classifies priority inversion / preemption / slow service |
| `traceprinter.py` | Parses QNX `traceprinter` output (kernel scheduler events + Lifeline user events) |
| `agent.py` | JSON-lines client for `agentd` |
| `mcp_server.py` | MCP tools: overview, threads, logs, incidents, investigate, capture, check, apply_fix (verified), inject_fault, report |
| `dashboard.py` + `web/` | Live dashboard, stdlib only |
| `report.py` | Markdown post-mortems |
| `cli.py` | `lifeline` command |

Tests: `pytest -q host/tests` (real captures from the Linux shim plus a
synthetic QNX kernel trace).
