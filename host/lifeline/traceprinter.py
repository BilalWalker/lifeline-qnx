"""Parse QNX `traceprinter` output into Lifeline events.

A tracelogger capture gives what the flight recorder cannot: the kernel's
own view of every thread state change (RUNNING, READY, SEND, REPLY, ...) on
every CPU. Lifeline's components mirror their flight-recorder events into
the kernel trace as user string events ("ll <kind> <name> <a> <b>"), so both
views line up on one time base.

The parser is deliberately tolerant: it keys on the stable parts of the
format (`t:0x... CPU:nn CLASS :EVENT  key:value ...`), unwraps the 32-bit
cycle counter, converts with TRACE_CYCLES_PER_SEC, joins continuation lines,
and attributes user events to the thread running on that CPU at the time.
Lines it does not understand are counted and skipped.
"""
from __future__ import annotations

import re
from dataclasses import dataclass, field, replace
from pathlib import Path

from .events import Event, Trace

LINE = re.compile(r"^t:0x(?P<t>[0-9a-fA-F]+)\s+CPU:(?P<cpu>\d+)\s+(?P<cls>[A-Z_]+)\s*:\s*(?P<rest>.*)$")
KV = re.compile(r"(\w+):(\"[^\"]*\"|\S+)")
STR = re.compile(r"STR:\s*\"(?P<s>[^\"]*)\"")
QUOTED = re.compile(r"\"(?P<s>ll [^\"]*)\"")

# THREAD event names -> state names used by the analyzer
TH_STATES = {
    "THRUNNING": "RUNNING", "THREADY": "READY", "THSEND": "SEND", "THREPLY": "REPLY",
    "THRECEIVE": "RECEIVE", "THNANOSLEEP": "NANOSLEEP", "THMUTEX": "MUTEX",
    "THCONDVAR": "CONDVAR", "THSEM": "SEM", "THSIGWAITINFO": "SIGWAITINFO",
    "THSIGSUSPEND": "SIGSUSPEND", "THJOIN": "JOIN", "THINTR": "INTR", "THSTOPPED": "STOPPED",
    "THDEAD": "DEAD", "THDESTROY": "DEAD", "THWAITTHREAD": "WAITTHREAD",
    "THWAITPAGE": "WAITPAGE", "THSTACK": "STACK", "THNET_SEND": "NET_SEND",
    "THNET_REPLY": "NET_REPLY", "THWAITCTX": "WAITCTX",
}


@dataclass
class ParseStats:
    lines: int = 0
    events: int = 0
    thread_events: int = 0
    user_events: int = 0
    skipped: int = 0
    cycles_per_sec: int = 0
    process_names: dict[int, str] = field(default_factory=dict)


def _logical_lines(text: str):
    """Join continuation lines (multi-line PROCCREATE_NAME etc.)."""
    cur = None
    for raw in text.splitlines():
        if raw.startswith("t:0x"):
            if cur is not None:
                yield cur
            cur = raw.rstrip()
        elif cur is not None and raw.strip():
            cur += " " + raw.strip()
        else:
            yield raw
    if cur is not None:
        yield cur


def parse(text: str) -> tuple[Trace, ParseStats]:
    st = ParseStats()
    m = re.search(r"TRACE_CYCLES_PER_SEC::\s*(\d+)", text)
    st.cycles_per_sec = int(m.group(1)) if m else 1_000_000_000
    ns_per_cycle = 1e9 / st.cycles_per_sec

    events: list[Event] = []
    running: dict[int, tuple[int, int, int]] = {}   # cpu -> (pid, tid, prio)
    prio_of: dict[tuple[int, int], int] = {}
    last_raw = None
    wrap = 0

    for line in _logical_lines(text):
        st.lines += 1
        lm = LINE.match(line)
        if not lm:
            continue
        raw = int(lm.group("t"), 16)
        if last_raw is not None and raw < last_raw and last_raw - raw > 0x80000000:
            wrap += 1 << 32
        last_raw = raw
        t = int((raw + wrap) * ns_per_cycle)
        cpu = int(lm.group("cpu"))
        cls = lm.group("cls")
        rest = lm.group("rest")
        ev_name = rest.split()[0] if rest.split() else ""
        kv = {k: v.strip('"') for k, v in KV.findall(rest)}

        if cls == "THREAD" and ev_name in TH_STATES:
            try:
                pid, tid = int(kv["pid"]), int(kv["tid"])
            except (KeyError, ValueError):
                st.skipped += 1
                continue
            prio = int(kv["priority"]) if kv.get("priority", "").lstrip("-").isdigit() \
                else prio_of.get((pid, tid), -1)
            prio_of[(pid, tid)] = prio
            state = TH_STATES[ev_name]
            if state == "RUNNING":
                running[cpu] = (pid, tid, prio)
            elif running.get(cpu, (0, 0, 0))[:2] == (pid, tid):
                running.pop(cpu, None)
            events.append(Event(t, "state", pid, tid, prio, state, cpu=cpu))
            st.thread_events += 1
            continue

        if cls == "PROCESS" and "NAME" in ev_name:
            try:
                pid = int(kv["pid"])
                st.process_names[pid] = Path(kv.get("name", "")).name or f"pid {pid}"
            except (KeyError, ValueError):
                pass
            continue

        if cls in ("USREVENT", "USER"):
            sm = STR.search(rest) or QUOTED.search(rest)
            if not sm or not sm.group("s").startswith("ll "):
                continue
            parts = sm.group("s").split()
            # "ll <kind> <name> <a> <b> [<prio>]"
            if len(parts) < 5:
                st.skipped += 1
                continue
            _, kind, name, a, b = parts[:5]
            pid, tid, prio = running.get(cpu, (0, 0, -1))
            try:
                if len(parts) >= 6:
                    prio = int(parts[5])   # the thread's own view: exact, incl. inheritance
                events.append(Event(t, kind, pid, tid, prio, "" if name == "-" else name,
                                    int(a), int(b), cpu=cpu))
                st.user_events += 1
            except ValueError:
                st.skipped += 1
            continue

    events = _fill_state_prios(events)
    st.events = len(events)
    names = dict(st.process_names)
    trace = Trace(events, names, {}, source="qnx-kernel-trace")
    return trace, st


def _fill_state_prios(events: list[Event]) -> list[Event]:
    """QNX 8.0 THREAD events carry no priority. Lifeline's own events do
    (each thread logs its current priority), so give every state event of a
    Lifeline thread the priority that thread last reported, or the first one
    it reports if the state change comes before any of its events."""
    first: dict[tuple[int, int], int] = {}
    for e in events:
        if e.kind != "state" and e.prio >= 0:
            first.setdefault((e.pid, e.tid), e.prio)
    last: dict[tuple[int, int], int] = {}
    out = []
    for e in events:
        key = (e.pid, e.tid)
        if e.kind != "state":
            if e.prio >= 0:
                last[key] = e.prio
        elif e.prio < 0:
            p = last.get(key, first.get(key, -1))
            if p >= 0:
                e = replace(e, prio=p)
        out.append(e)
    return out


def parse_file(path: str | Path) -> tuple[Trace, ParseStats]:
    return parse(Path(path).read_text(encoding="utf-8", errors="replace"))
