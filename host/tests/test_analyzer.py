"""Analyzer tests against real flight-recorder captures from the Linux shim
(scripts/capture-fixtures.sh) and a synthetic QNX traceprinter capture."""
import json
from pathlib import Path

import pytest

from lifeline import analyzer, contracts, traceprinter
from lifeline.events import load_jsonl, trace_from_incident

FX = Path(__file__).parent / "fixtures"
ROOT = Path(__file__).resolve().parents[2]


@pytest.fixture(scope="module")
def k():
    return contracts.load(ROOT / "contracts.toml")


@pytest.fixture(scope="module")
def inversion(k):
    inc = json.loads((FX / "inversion.incident.json").read_text())
    tr = trace_from_incident(inc, load_jsonl(FX / "inversion.events.jsonl"))
    return analyzer.analyze(tr, k)


def test_contracts_file_matches_target_defaults(k):
    assert k.cycle_max_us == 2000
    assert k.period_us == 10000
    assert k.jitter_max_us == 3000


def test_inversion_fails_contract(inversion):
    assert not inversion.passed
    assert inversion.cycles_late > 0
    assert inversion.latency_max_us > 2000


def test_inversion_is_named_with_the_right_actors(inversion):
    f = inversion.findings[0]
    assert f.kind == "priority_inversion"
    assert f.severity == "critical"
    assert "doser" in f.title and "pumpdrv" in f.title and "telemetry" in f.title
    n = f.numbers
    assert n["client_prio"] == 40
    assert n["server_prio_while_serving"] == 10
    assert n["interferer_prio"] == 20
    # the interferer accounts for most of the extra latency
    assert n["interferer_overlap_us"] > (n["worst_latency_us"] - 2000) * 0.5


def test_inversion_fix_is_actionable(inversion):
    fix = inversion.findings[0].fixes[0]
    assert fix == {**fix, "action": "set", "key": "fixed_priority", "value": 0}
    assert "_NTO_CHF_FIXED_PRIORITY" in fix["what"]


def test_every_late_cycle_explained(inversion):
    assert all(c.verdict == "priority_inversion" for c in inversion.late)


def test_timeline_shows_the_chain(inversion):
    ev = "\n".join(inversion.findings[0].evidence)
    assert "MsgSend → pump" in ev
    assert "pumpdrv@10" in ev and "MsgReceive from doser" in ev
    assert "telemetry@20" in ev


def test_to_dict_is_json_serialisable(inversion):
    d = inversion.to_dict()
    json.dumps(d)
    assert d["passed"] is False
    assert d["worst_cycles"][0]["verdict"] == "priority_inversion"


def test_healthy_capture_passes(k):
    flight = json.loads((FX / "healthy.flight.json").read_text())
    ov = json.loads((FX / "healthy.overview.json").read_text())
    an = analyzer.analyze(trace_from_incident(ov, flight["events"]), k)
    assert an.passed
    assert an.cycles_total > 20
    assert an.findings == []


# --------------------------------------------------- QNX kernel trace path

def synth_traceprinter(events, names, cycles_per_sec=1_000_000_000, start_raw=0xFFFF0000):
    """Render a traceprinter-style capture from flight-recorder events: every
    app event becomes an `ll ...` user string event, and thread state
    changes are derived the way the QNX kernel would log them. The counter
    starts just below 2^32 to exercise wrap-around."""
    t0 = events[0]["t"]
    lines = [
        "TRACEPRINTER version 1.02",
        " -- HEADER FILE INFORMATION --",
        f"  TRACE_CYCLES_PER_SEC:: {cycles_per_sec}",
        " -- KERNEL EVENTS --",
    ]
    def ts(t):
        return f"t:0x{(start_raw + (t - t0)) & 0xFFFFFFFF:08x}"

    for pid, n in names.items():
        lines.append(f"{ts(t0)} CPU:00 PROCESS :PROCCREATE_NAME")
        lines.append(f"                      ppid:1")
        lines.append(f"                       pid:{pid}")
        lines.append(f"                      name:/tmp/lifeline/{n}")
    running = None
    for e in events:
        tag = ts(e["t"])
        pid, tid, prio = e["pid"], e["tid"], e["prio"]
        # whoever logs an event is on the CPU: the kernel would have logged
        # the switch (THREADY for the preempted thread, THRUNNING for us)
        if running != (pid, tid):
            if running:
                lines.append(f"{tag} CPU:00 THREAD  :THREADY       pid:{running[0]} "
                             f"tid:{running[1]}")
            lines.append(f"{tag} CPU:00 THREAD  :THRUNNING     pid:{pid} tid:{tid} "
                         f"priority:{prio}")
            running = (pid, tid)
        blocks = {"send": "THREPLY", "reply": "THRECEIVE"}.get(e["kind"])
        if e["kind"] == "user" and e["name"] == "burst_end":
            blocks = "THNANOSLEEP"
        name = e["name"] or "-"
        lines.append(f'{tag} CPU:00 USREVENT:EVENT:{100 + 1}, STR:"ll {e["kind"]} {name} '
                     f'{e["a"]} {e["b"]} {prio}"')
        if blocks:
            lines.append(f"{tag} CPU:00 THREAD  :{blocks:<13} pid:{pid} tid:{tid}")
            running = None
    return "\n".join(lines) + "\n"


def test_traceprinter_parse_and_analyze(k):
    raw = [json.loads(l) for l in (FX / "inversion.events.jsonl").read_text().splitlines() if l]
    inc = json.loads((FX / "inversion.incident.json").read_text())
    names = {c["pid"]: c["name"] for c in inc["components"]}
    text = synth_traceprinter(raw, names)
    tr, stats = traceprinter.parse(text)
    assert stats.user_events == len(raw)
    assert stats.thread_events > 0
    assert set(stats.process_names.values()) >= {"doser", "pumpdrv", "telemetry"}
    # wrap-around unwrapped: time strictly follows the original spacing
    assert tr.events[-1].t - tr.events[0].t == raw[-1]["t"] - raw[0]["t"]

    for c in inc["components"]:
        tr.base_prio[c["pid"]] = c["prio"]
    an = analyzer.analyze(tr, k)
    assert an.source == "qnx-kernel-trace"
    assert not an.passed
    assert an.findings[0].kind == "priority_inversion"
    assert an.findings[0].numbers["server_prio_while_serving"] == 10


def test_traceprinter_tolerates_noise():
    text = "garbage\nt:0xzz CPU:00 nonsense\nt:0x00000010 CPU:01 THREAD  :THREADY pid:5\n"
    tr, stats = traceprinter.parse(text)
    assert tr.events == []
    assert stats.skipped == 1

# ------------------------------------------------- real QNX 8.0 kernel trace

def test_real_qnx_kernel_trace_finds_inversion(k):
    """traceprinter output captured on QNX 8.0 (x86_64 QEMU) while the pump
    driver's channel had _NTO_CHF_FIXED_PRIORITY: the kernel's own scheduler
    events plus Lifeline's user string events, nothing from the flight
    recorder."""
    import gzip
    text = gzip.open(FX / "qnx_inversion.traceprinter.txt.gz", "rt").read()
    tr, stats = traceprinter.parse(text)
    assert stats.thread_events > 1000 and stats.user_events > 500
    ov = json.loads((FX / "qnx_inversion.overview.json").read_text())
    for c in ov["components"]:
        tr.names[c["pid"]] = c["name"]
    an = analyzer.analyze(tr, k)
    assert an.source == "qnx-kernel-trace"
    assert not an.passed and an.cycles_late >= 10
    f = an.findings[0]
    assert f.kind == "priority_inversion"
    assert (f.numbers["client_prio"], f.numbers["server_prio_while_serving"],
            f.numbers["interferer_prio"]) == (40, 10, 20)
    ev = "\n".join(f.evidence)
    assert "[kernel] REPLY" in ev and "[kernel] READY" in ev
