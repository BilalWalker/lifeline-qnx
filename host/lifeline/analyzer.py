"""Turn raw trace events into facts an engineer (or an AI) can reason about.

For every dose cycle the analyzer rebuilds the message-passing chain

    doser --MsgSend--> server   (wait to be received, service, reply)

and, for the slow part of that chain, asks who held the CPU. The key
question for a real-time system is not "what was slow" but "who ran instead
of me, and at what priority". A server that serves a priority-40 client at
priority 10 while a priority-20 thread runs is an unbounded priority
inversion; the analyzer names it with numbers.

Busy intervals come from the kernel trace (THREAD RUNNING segments) when one
is available, otherwise from the components' own markers in the flight
recorder (burst_start/end, hw_xfer_start/end).
"""
from __future__ import annotations

from collections import defaultdict
from dataclasses import asdict, dataclass, field
from statistics import median

from .contracts import Contracts
from .events import Event, Trace

US = 1000  # ns per us


@dataclass
class Interval:
    pid: int
    tid: int
    prio: int
    start: int
    end: int
    what: str

    def overlap(self, a: int, b: int) -> int:
        return max(0, min(self.end, b) - max(self.start, a))


@dataclass
class Call:
    """One MsgSend from the client, matched with the server side."""
    peer: str
    send_t: int
    done_t: int
    client_prio: int
    server_pid: int = 0
    server_tid: int = 0
    recv_t: int = 0
    reply_t: int = 0
    server_prio: int = -1           # priority the server handled the message at
    server_base_prio: int = -1
    work_us: float = 0.0            # instrumented work inside the service

    @property
    def total_us(self) -> float:
        return (self.done_t - self.send_t) / US

    @property
    def wait_us(self) -> float:      # sent, not yet received: server not running
        return (self.recv_t - self.send_t) / US if self.recv_t else self.total_us

    @property
    def service_us(self) -> float:
        return (self.reply_t - self.recv_t) / US if self.recv_t and self.reply_t else 0.0


@dataclass
class Interference:
    pid: int
    name: str
    prio: int
    overlap_us: float
    what: str


@dataclass
class CycleReport:
    seq: int
    start: int
    end: int
    latency_us: float
    period_us: float | None
    calls: list[Call] = field(default_factory=list)
    culprit_call: Call | None = None
    interference: list[Interference] = field(default_factory=list)
    verdict: str = "ok"             # ok | priority_inversion | preempted_by_higher |
                                    # slow_service | late_receive | unknown
    explanation: str = ""


@dataclass
class Finding:
    kind: str
    severity: str
    title: str
    summary: str
    evidence: list[str]
    fixes: list[dict]
    cycles: list[int]
    numbers: dict


@dataclass
class Analysis:
    source: str
    cycles_total: int
    cycles_late: int
    latency_p50_us: float
    latency_p99_us: float
    latency_max_us: float
    jitter_max_us: float
    contract_cycle_us: int
    contract_jitter_us: int
    findings: list[Finding]
    late: list[CycleReport]
    names: dict[int, str]

    @property
    def passed(self) -> bool:
        return self.cycles_late == 0 and self.jitter_max_us <= self.contract_jitter_us

    def to_dict(self, max_cycles: int = 5) -> dict:
        d = {
            "source": self.source,
            "passed": self.passed,
            "cycles_total": self.cycles_total,
            "cycles_late": self.cycles_late,
            "latency_us": {"p50": round(self.latency_p50_us, 1),
                           "p99": round(self.latency_p99_us, 1),
                           "max": round(self.latency_max_us, 1)},
            "jitter_max_us": round(self.jitter_max_us, 1),
            "contracts": {"dose_cycle_max_us": self.contract_cycle_us,
                          "dose_period_max_jitter_us": self.contract_jitter_us},
            "findings": [asdict(f) for f in self.findings],
            "worst_cycles": [],
        }
        for c in sorted(self.late, key=lambda c: -c.latency_us)[:max_cycles]:
            d["worst_cycles"].append({
                "seq": c.seq, "latency_us": round(c.latency_us, 1), "verdict": c.verdict,
                "explanation": c.explanation,
                "calls": [{"peer": k.peer, "total_us": round(k.total_us, 1),
                           "wait_to_receive_us": round(k.wait_us, 1),
                           "service_us": round(k.service_us, 1),
                           "client_prio": k.client_prio, "server_prio": k.server_prio,
                           "server": self.names.get(k.server_pid, k.server_pid)}
                          for k in c.calls],
                "interference": [asdict(i) for i in c.interference],
            })
        return d


# ------------------------------------------------------------------ helpers

def _pct(sorted_vals: list[float], p: float) -> float:
    if not sorted_vals:
        return 0.0
    i = min(len(sorted_vals) - 1, int(round(p / 100 * (len(sorted_vals) - 1))))
    return sorted_vals[i]


def busy_intervals(trace: Trace) -> list[Interval]:
    """Who held a CPU, when. Kernel RUNNING segments if present, else app
    markers."""
    out: list[Interval] = []
    # pid 1 is procnto: the idle thread and kernel threads, not competitors
    kernel = [e for e in trace.events if e.kind == "state" and e.pid != 1]
    if kernel:
        # one running thread per CPU: a segment ends when that thread changes
        # state or another thread starts running on the same CPU
        on_cpu: dict[int, Event] = {}
        for e in kernel:
            for cpu, cur in list(on_cpu.items()):
                if cur.tid == e.tid and cur.pid == e.pid or (e.name == "RUNNING" and cpu == e.cpu):
                    out.append(Interval(cur.pid, cur.tid, cur.prio, cur.t, e.t, "running"))
                    del on_cpu[cpu]
            if e.name == "RUNNING":
                on_cpu[e.cpu] = e
        end = trace.events[-1].t if trace.events else 0
        for cur in on_cpu.values():
            out.append(Interval(cur.pid, cur.tid, cur.prio, cur.t, end, "running"))
        return [i for i in out if i.end > i.start]

    open_: dict[tuple[int, str, int], Event] = {}
    pairs = {"burst_start": "burst_end", "hw_xfer_start": "hw_xfer_end"}
    ends = {v: k for k, v in pairs.items()}
    for e in trace.events:
        if e.kind != "user":
            continue
        if e.name in pairs:
            open_[(e.pid, e.name, e.a)] = e
        elif e.name in ends:
            s = open_.pop((e.pid, ends[e.name], e.a), None)
            if s is not None:
                what = "cpu burst" if s.name == "burst_start" else "device transfer"
                out.append(Interval(s.pid, s.tid, s.prio, s.t, e.t, what))
    return out


def find_cycles(trace: Trace) -> list[tuple[int, int, int, int]]:
    """(seq, start_t, end_t, doser_pid) for every complete cycle."""
    starts: dict[int, Event] = {}
    cycles = []
    for e in trace.events:
        if e.kind != "user":
            continue
        if e.name == "cycle_start":
            starts[e.a] = e
        elif e.name == "cycle_end" and e.a in starts:
            s = starts.pop(e.a)
            cycles.append((e.a, s.t, e.t, s.pid))
    return cycles


def match_calls(trace: Trace, pid: int, start: int, end: int) -> list[Call]:
    evs = list(trace.between(start, end))
    calls: list[Call] = []
    pending: dict[str, Call] = {}
    for e in evs:
        if e.pid != pid:
            continue
        if e.kind == "send":
            pending[e.name] = Call(e.name, e.t, 0, e.prio)
        elif e.kind == "send_done" and e.name in pending:
            c = pending.pop(e.name)
            c.done_t = e.t
            calls.append(c)
    for c in calls:
        for e in trace.between(c.send_t, c.done_t):
            if e.kind == "receive" and e.a == pid and not c.recv_t:
                c.recv_t, c.server_pid, c.server_tid, c.server_prio = e.t, e.pid, e.tid, e.prio
            elif e.kind == "reply" and c.recv_t and e.pid == c.server_pid and e.a == pid:
                c.reply_t = e.t
        if c.server_pid:
            c.server_base_prio = trace.base_prio.get(c.server_pid, -1)
            work = [i for i in busy_intervals_cache(trace)
                    if i.pid == c.server_pid and i.what == "device transfer"
                    and i.start >= c.recv_t and i.end <= (c.reply_t or c.done_t)]
            c.work_us = sum((i.end - i.start) for i in work) / US
    return calls


_BUSY_CACHE: dict[int, list[Interval]] = {}


def busy_intervals_cache(trace: Trace) -> list[Interval]:
    key = id(trace)
    if key not in _BUSY_CACHE:
        _BUSY_CACHE.clear()
        _BUSY_CACHE[key] = busy_intervals(trace)
    return _BUSY_CACHE[key]


# ------------------------------------------------------------- per cycle

def explain_cycle(trace: Trace, seq: int, start: int, end: int, pid: int,
                  limit_us: int) -> CycleReport:
    rep = CycleReport(seq, start, end, (end - start) / US, None)
    rep.calls = match_calls(trace, pid, start, end)
    if not rep.calls:
        rep.verdict, rep.explanation = "unknown", "no message-passing calls recorded in this cycle"
        return rep
    culprit = max(rep.calls, key=lambda c: c.total_us)
    rep.culprit_call = culprit
    server = trace.label(culprit.server_pid) if culprit.server_pid else culprit.peer

    # who ran while we were waiting on that server?
    win_a, win_b = culprit.send_t, culprit.reply_t or culprit.done_t
    by_pid: dict[int, Interference] = {}
    for iv in busy_intervals_cache(trace):
        if iv.pid in (pid, culprit.server_pid):
            continue
        ov = iv.overlap(win_a, win_b)
        if ov <= 0:
            continue
        cur = by_pid.get(iv.pid)
        if cur is None:
            by_pid[iv.pid] = Interference(iv.pid, trace.name(iv.pid),
                                          iv.prio if iv.prio >= 0 else trace.base_prio.get(iv.pid, -1),
                                          ov / US, iv.what)
        else:
            cur.overlap_us += ov / US
    rep.interference = sorted(by_pid.values(), key=lambda i: -i.overlap_us)

    cp, sp = culprit.client_prio, culprit.server_prio
    top = rep.interference[0] if rep.interference else None
    inherited = sp >= cp if sp >= 0 else None

    if rep.latency_us <= limit_us:
        rep.verdict = "ok"
        rep.explanation = f"cycle took {rep.latency_us:.0f} us (budget {limit_us} us)"
    elif top and inherited is False and sp < top.prio < cp:
        rep.verdict = "priority_inversion"
        rep.explanation = (
            f"{trace.name(pid)} (prio {cp}) was blocked {culprit.total_us:.0f} us on "
            f"{server}, which handled the message at prio {sp} instead of inheriting "
            f"{cp}; meanwhile {top.name} (prio {top.prio}) ran {top.overlap_us:.0f} us "
            f"({top.what}) and kept {trace.name(culprit.server_pid)} off the CPU")
    elif top and top.prio > cp:
        rep.verdict = "preempted_by_higher"
        rep.explanation = (
            f"{top.name} at prio {top.prio} (above the client's {cp}) ran "
            f"{top.overlap_us:.0f} us during the call to {server}")
    elif culprit.service_us > 0 and culprit.service_us >= culprit.wait_us and not top:
        rep.verdict = "slow_service"
        rep.explanation = (
            f"{server} spent {culprit.service_us:.0f} us serving the request "
            f"({culprit.work_us:.0f} us of device transfer)")
    elif culprit.wait_us > culprit.service_us:
        rep.verdict = "late_receive"
        rep.explanation = (
            f"message to {server} waited {culprit.wait_us:.0f} us before it was received"
            + (f"; {top.name} (prio {top.prio}) ran {top.overlap_us:.0f} us meanwhile" if top else ""))
    else:
        rep.verdict = "unknown"
        rep.explanation = f"slowest call: {culprit.peer} took {culprit.total_us:.0f} us"
    return rep


# ----------------------------------------------------------------- top level

def analyze(trace: Trace, contracts: Contracts) -> Analysis:
    _BUSY_CACHE.clear()
    cycles = find_cycles(trace)
    lat = sorted((e - s) / US for _, s, e, _ in cycles)
    periods = [(cycles[i][1] - cycles[i - 1][1]) / US for i in range(1, len(cycles))
               if cycles[i][0] == cycles[i - 1][0] + 1]
    jitter = max((abs(p - contracts.period_us) for p in periods), default=0.0)

    late: list[CycleReport] = []
    for seq, s, e, pid in cycles:
        if (e - s) / US > contracts.cycle_max_us:
            late.append(explain_cycle(trace, seq, s, e, pid, contracts.cycle_max_us))

    findings = summarize(trace, late, contracts)
    return Analysis(
        source=trace.source,
        cycles_total=len(cycles), cycles_late=len(late),
        latency_p50_us=median(lat) if lat else 0.0,
        latency_p99_us=_pct(lat, 99), latency_max_us=lat[-1] if lat else 0.0,
        jitter_max_us=jitter,
        contract_cycle_us=contracts.cycle_max_us, contract_jitter_us=contracts.jitter_max_us,
        findings=findings, late=late, names=dict(trace.names),
    )


def summarize(trace: Trace, late: list[CycleReport], contracts: Contracts) -> list[Finding]:
    groups: dict[tuple, list[CycleReport]] = defaultdict(list)
    for r in late:
        k = r.culprit_call
        top = r.interference[0] if r.interference else None
        groups[(r.verdict, k.server_pid if k else 0, top.pid if top else 0)].append(r)

    findings: list[Finding] = []
    for (verdict, server_pid, intr_pid), reps in sorted(groups.items(), key=lambda kv: -len(kv[1])):
        worst = max(reps, key=lambda r: r.latency_us)
        call = worst.culprit_call
        client = trace.name(trace_pid_of(trace, worst))
        server = trace.name(server_pid) if server_pid else (call.peer if call else "?")
        intr = trace.name(intr_pid) if intr_pid else None
        top = worst.interference[0] if worst.interference else None
        n = len(reps)
        evidence = timeline(trace, worst)
        numbers = {
            "late_cycles": n,
            "worst_latency_us": round(worst.latency_us, 1),
            "budget_us": contracts.cycle_max_us,
            "client_prio": call.client_prio if call else None,
            "server_prio_while_serving": call.server_prio if call else None,
            "server_base_prio": call.server_base_prio if call else None,
            "interferer_prio": top.prio if top else None,
            "interferer_overlap_us": round(top.overlap_us, 1) if top else None,
            "wait_to_receive_us": round(call.wait_us, 1) if call else None,
            "service_us": round(call.service_us, 1) if call else None,
        }
        if verdict == "priority_inversion":
            findings.append(Finding(
                kind="priority_inversion", severity="critical",
                title=f"Priority inversion through message passing: {client} → {server} ← {intr}",
                summary=(
                    f"In {n} late cycle{'s' if n != 1 else ''} the {client} (prio {call.client_prio}) "
                    f"was REPLY-blocked on {server}, which served it at its own prio "
                    f"{call.server_prio} instead of inheriting {call.client_prio}. {intr} "
                    f"(prio {top.prio}) preempted {server} for {top.overlap_us:.0f} us in the worst "
                    f"cycle ({worst.latency_us:.0f} us vs a {contracts.cycle_max_us} us budget). "
                    f"QNX message passing normally floats the server to the client's priority; "
                    f"a channel created with _NTO_CHF_FIXED_PRIORITY disables that, which makes "
                    f"the delay unbounded: it lasts as long as {intr}'s burst."),
                evidence=evidence,
                fixes=[
                    {"action": "set", "key": "fixed_priority", "value": 0,
                     "what": f"Recreate {server}'s channel without _NTO_CHF_FIXED_PRIORITY so it "
                             f"inherits the client's priority while serving (QNX default).",
                     "why": "Removes the inversion at its source; bounded by the server's own work."},
                    {"action": "design", "what": f"Run {intr} below {server}'s base priority, "
                     f"or move it off the pump CPU with a runmask / its own adaptive partition.",
                     "why": "Defence in depth: bulk work should never compete with the pump island."},
                ],
                cycles=[r.seq for r in reps], numbers=numbers))
        elif verdict == "preempted_by_higher":
            findings.append(Finding(
                kind="preempted_by_higher", severity="high",
                title=f"{client} preempted by higher-priority {intr}",
                summary=(f"{intr} (prio {top.prio}) outranks {client} (prio {call.client_prio}) and "
                         f"ran {top.overlap_us:.0f} us inside the dose cycle. This is the scheduler "
                         f"doing what it was told: the priority assignment is wrong."),
                evidence=evidence,
                fixes=[{"action": "design", "what": f"Lower {intr} below {client}, or pin it to another CPU.",
                        "why": "The dose loop must be the highest-priority work on its CPU."}],
                cycles=[r.seq for r in reps], numbers=numbers))
        elif verdict == "slow_service" and len(reps) <= 2:
            # one or two isolated stalls with nothing else runnable on the
            # system: the CPU was taken from outside (hypervisor, host,
            # SMI), not by anything Lifeline controls
            findings.append(Finding(
                kind="transient_stall", severity="low",
                title=f"Isolated stall while {server} served {client}",
                summary=(f"{server} was running at prio {numbers.get('server_prio_while_serving', '?')} "
                         f"with no competing thread, yet one request took {call.service_us:.0f} us. "
                         f"Nothing in the system was runnable instead, so the CPU was taken from "
                         f"outside it: on a virtual target this is host or hypervisor steal time. "
                         f"Recurring stalls on real hardware point to SMIs or a driver problem."),
                evidence=evidence,
                fixes=[{"action": "design", "what": "On virtual targets, pin the VM's vCPUs or raise "
                        "the budget; on hardware, check for SMIs and interrupt load.",
                        "why": "The stall is outside Lifeline's control."}],
                cycles=[r.seq for r in reps], numbers=numbers))
        elif verdict == "slow_service":
            findings.append(Finding(
                kind="slow_service", severity="high",
                title=f"{server} is too slow to serve {client} within budget",
                summary=(f"{server} spent {call.service_us:.0f} us handling one request with no "
                         f"competing CPU load; the budget is {contracts.cycle_max_us} us for the "
                         f"whole cycle."),
                evidence=evidence,
                fixes=[{"action": "set", "key": "pump_xfer_us", "value": 800,
                        "what": "Bring the device transfer time back to spec (800 us)",
                        "why": "The transfer alone exceeds the cycle budget."}],
                cycles=[r.seq for r in reps], numbers=numbers))
        else:
            findings.append(Finding(
                kind=verdict, severity="medium",
                title=f"Late dose cycles ({verdict.replace('_', ' ')})",
                summary=worst.explanation, evidence=evidence, fixes=[],
                cycles=[r.seq for r in reps], numbers=numbers))
    return findings


def trace_pid_of(trace: Trace, rep: CycleReport) -> int:
    for e in trace.between(rep.start, rep.start):
        if e.kind == "user" and e.name == "cycle_start":
            return e.pid
    for e in trace.events:
        if e.kind == "user" and e.name == "cycle_start" and e.a == rep.seq:
            return e.pid
    return 0


def timeline(trace: Trace, rep: CycleReport, before_us: int = 3000) -> list[str]:
    """Human-readable event timeline of one cycle, relative to cycle start."""
    lines = []
    lo = rep.start - before_us * US
    keep = {"user", "send", "receive", "reply", "send_done", "state", "incident", "exit", "spawn"}
    # kernel state changes only for the threads in the story: the client,
    # its server, and the main interferer (not procnto or filesystem threads)
    actors = {trace_pid_of(trace, rep)}
    if rep.culprit_call and rep.culprit_call.server_pid:
        actors.add(rep.culprit_call.server_pid)
    actors.update(i.pid for i in rep.interference[:1])
    for e in trace.between(lo, rep.end + 200 * US):
        if e.kind not in keep:
            continue
        if e.kind == "state" and e.pid not in actors:
            continue
        if e.kind == "user" and e.name in ("burst_start", "burst_end") and \
                e.t < lo:
            continue
        rel = (e.t - rep.start) / US
        who = f"{trace.name(e.pid)}@{e.prio}"
        if e.kind == "user":
            what = e.name
        elif e.kind == "send":
            what = f"MsgSend → {e.name.removeprefix('lifeline_')}"
        elif e.kind == "send_done":
            what = f"reply from {e.name.removeprefix('lifeline_')} after {e.a / US:.0f} us"
        elif e.kind == "receive":
            what = f"MsgReceive from {trace.name(e.a)}"
        elif e.kind == "reply":
            what = f"MsgReply to {trace.name(e.a)}"
        elif e.kind == "state":
            what = f"[kernel] {e.name}"
        else:
            what = f"{e.kind} {e.name}"
        lines.append(f"{rel:+9.1f} us  {who:<14} {what}")
    return lines


def render_text(an: Analysis, verbose: bool = True) -> str:
    out = []
    status = "PASS" if an.passed else "FAIL"
    out.append(f"Lifeline timing analysis ({an.source}) — {status}")
    out.append(f"  dose cycles: {an.cycles_total}, late: {an.cycles_late} "
               f"(budget {an.contract_cycle_us} us)")
    out.append(f"  latency p50 {an.latency_p50_us:.0f} us, p99 {an.latency_p99_us:.0f} us, "
               f"max {an.latency_max_us:.0f} us; period jitter max {an.jitter_max_us:.0f} us "
               f"(budget {an.contract_jitter_us} us)")
    for f in an.findings:
        out.append("")
        out.append(f"[{f.severity.upper()}] {f.title}")
        out.append(f"  {f.summary}")
        if verbose and f.evidence:
            out.append("  worst cycle:")
            out.extend("    " + line for line in f.evidence[-40:])
        for i, fx in enumerate(f.fixes, 1):
            out.append(f"  fix {i}: {fx['what']}")
    return "\n".join(out)
