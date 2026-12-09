"""lifeline — command line for the Lifeline QNX pump.

  lifeline status                      live overview of the target
  lifeline threads | logs | incidents
  lifeline investigate INC-0002        root-cause an incident (--report for markdown)
  lifeline live [--ms 1000]            analyze the live system now
  lifeline analyze FILE                analyze a flight dump / incident / traceprinter file
  lifeline check FILE                  CI gate: exit 1 if a timing contract fails
  lifeline set KEY VALUE               change a knob (fixed_priority, telemetry_burst_us, ...)
  lifeline kill|hang|restart COMP      fault injection / recovery
  lifeline dashboard [--port 8077]     live web dashboard
  lifeline mcp                         MCP server (stdio) for Claude and other AI clients
  lifeline demo                        the whole story, narrated, end to end

Target: --target host:port or $LIFELINE_TARGET (default 127.0.0.1:7777).
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

from . import analyzer, contracts, report, traceprinter
from .agent import Agent, AgentError
from .events import Trace, infer_names, load_jsonl, trace_from_incident

USE_COLOR = sys.stdout.isatty() and os.environ.get("NO_COLOR") is None


def c(code: str, s: str) -> str:
    return f"\033[{code}m{s}\033[0m" if USE_COLOR else s


def green(s): return c("32", s)
def red(s): return c("31;1", s)
def yellow(s): return c("33", s)
def bold(s): return c("1", s)
def dim(s): return c("2", s)


# ----------------------------------------------------------------- loading

def load_trace_file(path: str) -> Trace:
    p = Path(path)
    text = p.read_text(encoding="utf-8", errors="replace")
    if "TRACEPRINTER" in text[:2000] or text.lstrip().startswith("t:0x"):
        tr, st = traceprinter.parse(text)
        print(dim(f"traceprinter: {st.thread_events} thread events, {st.user_events} "
                  f"Lifeline events, {len(st.process_names)} processes"), file=sys.stderr)
        _name_from_processes(tr)
        return tr
    if p.suffix == ".jsonl":
        tr = Trace(load_jsonl(p))
        inc_path = p.with_name(p.name.replace(".events.jsonl", ".json"))
        if inc_path.exists():
            tr = trace_from_incident(json.loads(inc_path.read_text()), tr.events)
        infer_names(tr)
        return tr
    doc = json.loads(text)
    if "incident" in doc and "events" in doc:      # agentd incident response
        tr = trace_from_incident(doc["incident"], doc["events"])
    elif "events" in doc:                           # agentd flight response
        tr = trace_from_incident({}, doc["events"])
    else:
        raise SystemExit(f"{path}: not a Lifeline trace")
    infer_names(tr)
    return tr


def _name_from_processes(tr: Trace) -> None:
    for pid, n in list(tr.names.items()):
        for comp in ("doser", "pumpdrv", "sensor", "telemetry", "guardian", "agentd"):
            if n.startswith(comp):
                tr.names[pid] = comp
    infer_names(tr)


# ---------------------------------------------------------------- printing

def print_status(ov: dict) -> None:
    p = ov["pump"]
    alarm = {0: green("none"), 1: red("OCCLUSION"), 2: red("FAIL-SAFE STOP")}.get(p["alarm"], "?")
    print(bold(f"Lifeline on {ov['platform']} ") + dim(f"v{ov['version']}, up {ov['uptime_s']:.0f} s"))
    print(f"  pump   {p['rate_ml_h']:7.2f} ml/h  (prescribed {p['prescribed_ml_h']:.1f}), "
          f"flow {p['flow_ml_h']:.2f} ml/h, pressure {p['pressure_kpa']:.1f} kPa, "
          f"delivered {p['delivered_ml']:.3f} ml, alarm {alarm}")
    cfg = ov["config"]
    inh = red("OFF (_NTO_CHF_FIXED_PRIORITY)") if cfg["fixed_priority"] else green("on")
    print(f"  config priority inheritance {inh}, telemetry burst {cfg['telemetry_burst_us']} us "
          f"/ {cfg['telemetry_period_us']} us")
    print(bold("  components"))
    for comp in ov["components"]:
        st = comp["state"]
        col = green if st == "running" else red
        print(f"    {comp['name']:<10} pid {comp['pid']:<6} prio {comp['prio']:<3} {col(st):<18} "
              f"restarts {comp['restarts']:<3} hangs {comp['hangs']:<3} "
              f"heartbeat {comp['heartbeat_age_ms']:.0f} ms ago")
    print(bold("  timing contracts"))
    for k in ov["contracts"]:
        mark = green("PASS") if k["ok"] else red("FAIL")
        print(f"    {mark}  {k['name']:<12} limit {k['limit_us']:>6} us  worst {k['worst_us']:>6} us"
              f"  violations {k['violations']}")
    s = ov.get("last_1s")
    if s:
        print(f"  last 1 s: {s['cycles']} cycles, latency p50 {s['latency_p50_us']} us, "
              f"p99 {s['latency_p99_us']} us, max {s['latency_max_us']} us, "
              f"jitter max {s['jitter_max_us']} us")
    if ov.get("incidents_total"):
        print(f"  incidents: {ov['incidents_total']} (last {ov['last_incident']})")


def print_analysis(an: analyzer.Analysis, as_json: bool = False) -> None:
    if as_json:
        print(json.dumps(an.to_dict(), indent=2))
        return
    text = analyzer.render_text(an)
    first, _, rest = text.partition("\n")
    first = first.replace("PASS", green("PASS")).replace("FAIL", red("FAIL"))
    print(first)
    for line in rest.splitlines():
        if line.startswith("[CRITICAL]") or line.startswith("[HIGH]"):
            line = red(line)
        elif line.startswith("  fix"):
            line = green(line)
        print(line)


# ------------------------------------------------------------------- demo

def say(msg: str, pause: float) -> None:
    print()
    print(bold(c("36", "▶ " + msg)))
    time.sleep(pause)


def run_demo(a: Agent, pause: float) -> int:
    k = contracts.load()
    print(bold("LIFELINE — timing contracts, a flight recorder and an AI investigator on QNX"))
    a.set("fixed_priority", 0)
    a.wait_settled(1.5)

    say("1. A healthy infusion pump: 100 Hz dose loop, every cycle inside its 2 ms contract.", pause)
    print_status(a.overview())
    print_analysis(a.analyze_live(1000))

    say("2. Crash isolation: kill -9 the dose controller mid-infusion.", pause)
    print(a.request("kill", comp="doser")["result"])
    time.sleep(1.0)
    doser = next(x for x in a.overview()["components"] if x["name"] == "doser")
    print(f"   doser back in {doser['last_restart_us'] / 1000:.1f} ms, restarts={doser['restarts']}; "
          f"it resumed from the checkpoint and the pump kept running.")

    before = a.overview()["incidents_total"]
    say("3. A one-line config change: the pump driver's channel now uses "
        "_NTO_CHF_FIXED_PRIORITY.", pause)
    print(a.set("fixed_priority", 1))
    deadline = time.time() + 8
    inc_id = None
    while time.time() < deadline:
        time.sleep(0.5)
        ov = a.overview()
        if ov["incidents_total"] > before:
            inc_id = ov["last_incident"]
            break
    if not inc_id:
        print(red("no incident recorded — is the target overloaded?"))
        return 1
    time.sleep(0.4)
    print_status(a.overview())

    say(f"4. The guardian caught it: {inc_id}. Flight recorder snapshot → analyzer.", pause)
    inc, tr = a.incident_trace(inc_id)
    an = analyzer.analyze(tr, k)
    print_analysis(an)

    say("5. Apply the fix the analyzer proposed, then prove it.", pause)
    fix = an.findings[0].fixes[0] if an.findings and an.findings[0].fixes else \
        {"key": "fixed_priority", "value": 0}
    print(a.set(fix["key"], fix["value"]))
    a.wait_settled(2.5)
    after = a.analyze_live(1500)
    print_analysis(after)

    say("6. Post-mortem, generated from the evidence.", pause)
    print(report.incident_markdown(inc, an, after=after, applied=f"{fix['key']} = {fix['value']}"))
    return 0 if after.passed else 1


# -------------------------------------------------------------------- main

def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="lifeline", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--target", help="agentd host:port (default $LIFELINE_TARGET or 127.0.0.1:7777)")
    ap.add_argument("--contracts", help="contracts.toml (default: ./contracts.toml)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status")
    sub.add_parser("threads")
    p = sub.add_parser("logs"); p.add_argument("-n", type=int, default=40)
    sub.add_parser("incidents")
    p = sub.add_parser("investigate"); p.add_argument("id"); p.add_argument("--report", action="store_true"); p.add_argument("--json", action="store_true")
    p = sub.add_parser("live"); p.add_argument("--ms", type=int, default=1000); p.add_argument("--kernel", action="store_true"); p.add_argument("--json", action="store_true")
    p = sub.add_parser("analyze"); p.add_argument("file"); p.add_argument("--json", action="store_true")
    p = sub.add_parser("check"); p.add_argument("file")
    p = sub.add_parser("set"); p.add_argument("key"); p.add_argument("value", type=float)
    for verb in ("kill", "hang", "restart"):
        p = sub.add_parser(verb); p.add_argument("comp")
    p = sub.add_parser("dashboard"); p.add_argument("--port", type=int, default=8077); p.add_argument("--host", default="127.0.0.1")
    sub.add_parser("mcp")
    p = sub.add_parser("demo"); p.add_argument("--pause", type=float, default=2.0)
    args = ap.parse_args(argv)

    if sys.platform == "win32":
        try:
            sys.stdout.reconfigure(encoding="utf-8")
        except AttributeError:
            pass

    if args.target:
        os.environ["LIFELINE_TARGET"] = args.target
    k = contracts.load(args.contracts)

    if args.cmd in ("analyze", "check"):
        an = analyzer.analyze(load_trace_file(args.file), k)
        print_analysis(an, as_json=getattr(args, "json", False))
        return 0 if (args.cmd == "analyze" or an.passed) else 1
    if args.cmd == "mcp":
        from .mcp_server import main as mcp_main
        mcp_main()
        return 0
    if args.cmd == "dashboard":
        from .dashboard import serve
        serve(args.host, args.port, args.contracts)
        return 0

    a = Agent()
    try:
        if args.cmd == "status":
            print_status(a.overview())
        elif args.cmd == "threads":
            for t in a.request("threads")["threads"]:
                blk = f" -> blocked on {t['blocked_on']}" if t.get("blocked_on") else ""
                print(f"{t['process']:<10} pid {t['pid']:<6} tid {t['tid']:<6} prio {t['prio']:<3} "
                      f"{t['policy']:<5} {t['state']:<14} cpu {t['cpu']}{blk}")
        elif args.cmd == "logs":
            print("\n".join(a.request("logs", n=args.n)["lines"]))
        elif args.cmd == "incidents":
            for i in sorted((x for x in a.request("incidents")["incidents"] if x),
                            key=lambda i: i["id"]):
                print(f"{i['id']}  {i['contract']:<12} {i['measured_us']:>6} us > {i['limit_us']} us  "
                      f"cycle {i['cycle_seq']}  fixed_priority={i['config']['fixed_priority']}")
        elif args.cmd == "investigate":
            inc, tr = a.incident_trace(args.id)
            an = analyzer.analyze(tr, k)
            if args.report:
                print(report.incident_markdown(inc, an))
            else:
                print_analysis(an, as_json=args.json)
        elif args.cmd == "live":
            print_analysis(a.analyze_live(args.ms, kernel=args.kernel or None,
                                          contracts_path=args.contracts), as_json=args.json)
        elif args.cmd == "set":
            print(a.set(args.key, args.value))
        elif args.cmd in ("kill", "hang", "restart"):
            print(a.request(args.cmd, comp=args.comp)["result"])
        elif args.cmd == "demo":
            return run_demo(a, args.pause)
    except AgentError as e:
        print(red(f"error: {e}"), file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
