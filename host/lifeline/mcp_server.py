"""Lifeline MCP server: an AI's eyes and hands on a live QNX target.

Run:  lifeline mcp            (stdio; point Claude Desktop / Claude Code at it)
Target: $LIFELINE_TARGET (host:port of agentd, default 127.0.0.1:7777)

Design rules for the tools:
* The AI never sees raw megabytes of trace. The analyzer turns traces into
  findings with numbers and a short timeline; the AI reasons over those.
* Every change goes through a whitelisted knob on the guardian, is logged on
  the target, and `apply_fix` re-measures the contracts before it reports
  success: the AI has to prove a fix, not just claim one.
"""
from __future__ import annotations

import json
import time

try:  # mcp >= 2
    from mcp.server.mcpserver import MCPServer as _Server
except ImportError:  # mcp 1.x
    from mcp.server.fastmcp import FastMCP as _Server

from . import analyzer, contracts, report
from .agent import Agent, AgentError

INSTRUCTIONS = """\
You are connected to Lifeline, a safety-critical infusion-pump controller
running on QNX 8.0. Components (all on CPU 0, SCHED_FIFO): doser (prio 40,
100 Hz control loop), sensor (30), telemetry (20, bursty uploader), pumpdrv
(10, the /dev/pump resource manager), supervised by the guardian (60).
Timing contracts (contracts.toml) are checked on the target every 100 ms;
a violation opens an incident with a flight-recorder snapshot.

How to investigate: start with system_overview; for an incident call
investigate_incident; for live behaviour call capture_and_analyze. Explain
root causes in QNX terms (message passing, priority inheritance,
_NTO_CHF_FIXED_PRIORITY, runmasks, READY/REPLY-blocked states) and quote
the numbers. Only change the system with apply_fix, and always report the
before/after contract results it returns. Never claim a fix works without
that verification. inject_fault is for testing and demos only.
"""

mcp = _Server("lifeline", instructions=INSTRUCTIONS)
_agent: Agent | None = None

FIXABLE = {
    "fixed_priority": "1 = pump driver channel created with _NTO_CHF_FIXED_PRIORITY (no priority inheritance), 0 = QNX default inheritance",
    "telemetry_burst_us": "CPU burst length of the telemetry uploader",
    "telemetry_period_us": "period of the telemetry uploader",
    "pump_xfer_us": "simulated SPI transaction time of the pump driver",
    "prescribed_ml_h": "prescribed infusion rate",
    "sensor_occlusion": "1 = simulated line occlusion (fault), 0 = cleared",
}


def agent() -> Agent:
    global _agent
    if _agent is None:
        _agent = Agent()
    return _agent


def _err(e: Exception) -> dict:
    return {"ok": False, "error": str(e)}


@mcp.tool()
def system_overview() -> dict:
    """Live state of the pump system: process values, components (pid,
    priority, restarts, heartbeat age), configuration, timing contracts
    (ok / worst / violations) and latency statistics for the last second."""
    try:
        ov = agent().overview()
        ov.pop("ok", None)
        ov["target"] = agent().address
        return ov
    except AgentError as e:
        return _err(e)


@mcp.tool()
def list_threads() -> dict:
    """Kernel view of every Lifeline thread: priority (current and base),
    scheduling policy, state (RUNNING, READY, REPLY, RECEIVE, ...), CPU and
    CPU time. On QNX, SEND/REPLY-blocked threads also name the process they
    are blocked on."""
    try:
        return {"threads": agent().request("threads")["threads"]}
    except AgentError as e:
        return _err(e)


@mcp.tool()
def read_logs(lines: int = 60) -> dict:
    """Tail of the system log (guardian and components): starts, crashes,
    restarts, incidents, control actions."""
    try:
        return {"lines": agent().request("logs", n=max(1, min(lines, 500)))["lines"]}
    except AgentError as e:
        return _err(e)


@mcp.tool()
def list_incidents() -> dict:
    """Every recorded incident: which contract broke, by how much, and the
    configuration at the time."""
    try:
        incs = agent().request("incidents")["incidents"]
        incs = [i for i in incs if i]
        incs.sort(key=lambda i: i.get("id", ""))
        return {"incidents": [{k: i.get(k) for k in ("id", "contract", "measured_us",
                                                     "limit_us", "cycle_seq", "config",
                                                     "flight_events", "kernel_trace")}
                              for i in incs]}
    except AgentError as e:
        return _err(e)


@mcp.tool()
def investigate_incident(incident_id: str) -> dict:
    """Root-cause an incident from its flight-recorder snapshot. Returns the
    analyzer's findings (who was blocked on whom, at which priorities, who
    held the CPU, with numbers), the worst cycles, a timeline, and candidate
    fixes. Use incident ids from list_incidents, e.g. 'INC-0002'."""
    try:
        inc, tr = agent().incident_trace(incident_id)
        an = analyzer.analyze(tr, contracts.load())
        return {"incident": inc, "analysis": an.to_dict()}
    except AgentError as e:
        return _err(e)


@mcp.tool()
def capture_and_analyze(window_ms: int = 800, kernel_trace: bool = False) -> dict:
    """Record the live system for window_ms and analyze it against the timing
    contracts. kernel_trace=True uses QNX tracelogger (real scheduler events;
    QNX only), otherwise the always-on flight recorder."""
    try:
        an = agent().analyze_live(max(200, min(window_ms, 2000)), kernel=kernel_trace or None)
        return {"analysis": an.to_dict()}
    except AgentError as e:
        return _err(e)


@mcp.tool()
def check_contracts(window_ms: int = 1000) -> dict:
    """PASS/FAIL of every timing contract right now: the guardian's own view
    plus a fresh analysis of the last window_ms."""
    try:
        ov = agent().overview()
        an = agent().analyze_live(max(200, min(window_ms, 2000)), kernel=False)
        return {"passed": an.passed and all(k["ok"] for k in ov["contracts"]),
                "guardian_contracts": ov["contracts"],
                "measured": {"cycles": an.cycles_total, "late": an.cycles_late,
                             "p99_us": round(an.latency_p99_us, 1),
                             "max_us": round(an.latency_max_us, 1),
                             "jitter_max_us": round(an.jitter_max_us, 1)}}
    except AgentError as e:
        return _err(e)


@mcp.tool()
def apply_fix(key: str, value: float, reason: str, verify_ms: int = 1500) -> dict:
    """Change one whitelisted configuration knob on the target, then verify:
    measure the contracts before, apply, wait for the system to settle,
    measure again. `reason` is written to the target log. Keys:
    fixed_priority, telemetry_burst_us, telemetry_period_us, pump_xfer_us,
    prescribed_ml_h, sensor_occlusion."""
    if key not in FIXABLE:
        return {"ok": False, "error": f"'{key}' is not a fixable knob", "fixable": FIXABLE}
    if not reason.strip():
        return {"ok": False, "error": "a reason is required for every change"}
    try:
        a = agent()
        before = a.analyze_live(1000, kernel=False)
        result = a.set(key, value)
        # let a restarted driver come back, then measure a fresh window that
        # starts after the change
        verify_ms = max(500, min(verify_ms, 2000))
        a.wait_settled((1.2 if key == "fixed_priority" else 0.3) + verify_ms / 1000)
        after = a.analyze_live(verify_ms, kernel=False)
        return {
            "ok": True, "applied": f"{key} = {value:g}", "target_says": result, "reason": reason,
            "before": {"passed": before.passed, "late": before.cycles_late,
                       "cycles": before.cycles_total, "max_us": round(before.latency_max_us, 1)},
            "after": {"passed": after.passed, "late": after.cycles_late,
                      "cycles": after.cycles_total, "max_us": round(after.latency_max_us, 1),
                      "p99_us": round(after.latency_p99_us, 1)},
            "verified": after.passed,
        }
    except AgentError as e:
        return _err(e)


@mcp.tool()
def restart_component(component: str) -> dict:
    """Restart one component (sensor, pumpdrv, doser, telemetry) through the
    guardian. The doser resumes from its checkpoint (bumpless)."""
    try:
        return {"ok": True, "result": agent().request("restart", comp=component)["result"]}
    except AgentError as e:
        return _err(e)


@mcp.tool()
def inject_fault(fault: str, component: str = "doser") -> dict:
    """FOR TESTING AND DEMOS. fault is one of: crash (SIGKILL the component),
    hang (component stops responding and heartbeating), occlusion (blocked
    infusion line), clear_occlusion, inversion (pump driver loses priority
    inheritance)."""
    try:
        a = agent()
        if fault == "crash":
            r = a.request("kill", comp=component)["result"]
        elif fault == "hang":
            r = a.request("hang", comp=component)["result"]
        elif fault == "occlusion":
            r = a.set("sensor_occlusion", 1)
        elif fault == "clear_occlusion":
            r = a.set("sensor_occlusion", 0)
        elif fault == "inversion":
            r = a.set("fixed_priority", 1)
        else:
            return {"ok": False, "error": f"unknown fault '{fault}'"}
        return {"ok": True, "result": r}
    except AgentError as e:
        return _err(e)


@mcp.tool()
def write_incident_report(incident_id: str) -> dict:
    """A markdown post-mortem for an incident: impact, root cause with the
    evidence timeline, fix options, and (if the contracts now pass) the
    verification."""
    try:
        a = agent()
        inc, tr = a.incident_trace(incident_id)
        k = contracts.load()
        an = analyzer.analyze(tr, k)
        now = a.analyze_live(1000, kernel=False)
        return {"markdown": report.incident_markdown(inc, an, after=now)}
    except AgentError as e:
        return _err(e)


@mcp.prompt()
def investigate(incident_id: str = "") -> str:
    """On-call investigation of a Lifeline timing incident."""
    target = f"incident {incident_id}" if incident_id else "the most recent incident"
    return (
        f"Investigate {target} on the Lifeline pump. 1) system_overview and "
        "list_incidents. 2) investigate_incident. 3) Explain the root cause in QNX "
        "terms with the numbers (priorities, blocked time, who held the CPU). 4) Propose "
        "the smallest safe fix, apply it with apply_fix, and report the before/after "
        "contract results. 5) Finish with write_incident_report."
    )


def main() -> None:
    mcp.run("stdio")


if __name__ == "__main__":
    main()
