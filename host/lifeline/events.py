"""Event model shared by every trace source.

Two sources normalise into the same `Event` stream:

* the Lifeline flight recorder (JSON lines written by the target), and
* a QNX kernel trace printed by `traceprinter` (see traceprinter.py), whose
  user string events mirror the flight recorder's and whose THREAD events
  add real scheduling state.
"""
from __future__ import annotations

import json
from bisect import bisect_left, bisect_right
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable


@dataclass(frozen=True, slots=True)
class Event:
    t: int            # ns, monotonic
    kind: str         # user, send, receive, reply, send_done, pulse, prio, spawn, exit,
                      # incident, state (kernel), run (kernel)
    pid: int
    tid: int
    prio: int
    name: str = ""
    a: int = 0
    b: int = 0
    cpu: int = -1

    @staticmethod
    def from_dict(d: dict) -> "Event":
        return Event(
            t=int(d["t"]), kind=str(d["kind"]), pid=int(d.get("pid", 0)),
            tid=int(d.get("tid", 0)), prio=int(d.get("prio", -1)),
            name=str(d.get("name", "")), a=int(d.get("a", 0)), b=int(d.get("b", 0)),
            cpu=int(d.get("cpu", -1)),
        )


@dataclass
class Trace:
    """A time-sorted event list plus what we know about the processes."""

    events: list[Event]
    names: dict[int, str] = field(default_factory=dict)   # pid -> component name
    base_prio: dict[int, int] = field(default_factory=dict)  # pid -> configured prio
    source: str = "flight-recorder"

    def __post_init__(self) -> None:
        self.events.sort(key=lambda e: e.t)
        self._ts = [e.t for e in self.events]

    def name(self, pid: int) -> str:
        return self.names.get(pid, f"pid {pid}")

    def label(self, pid: int) -> str:
        n = self.names.get(pid)
        return f"{n} (pid {pid})" if n else f"pid {pid}"

    @property
    def t0(self) -> int:
        return self.events[0].t if self.events else 0

    def between(self, start: int, end: int) -> list[Event]:
        """Events with start <= t <= end (inclusive), in time order."""
        return self.events[bisect_left(self._ts, start):bisect_right(self._ts, end)]


def components_to_maps(components: Iterable[dict]) -> tuple[dict[int, str], dict[int, int]]:
    names: dict[int, str] = {}
    prios: dict[int, int] = {}
    for c in components or []:
        pid = int(c.get("pid") or 0)
        if pid > 0:
            names[pid] = str(c.get("name", ""))
            if "prio" in c:
                prios[pid] = int(c["prio"])
    return names, prios


def load_jsonl(path: str | Path) -> list[Event]:
    out = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                out.append(Event.from_dict(json.loads(line)))
    return out


def trace_from_incident(incident: dict, events: list[dict] | list[Event]) -> Trace:
    names, prios = components_to_maps(incident.get("components", []))
    evs = [e if isinstance(e, Event) else Event.from_dict(e) for e in events]
    return Trace(evs, names, prios)


def infer_names(trace: Trace) -> None:
    """Fill missing pid names from the events themselves (works without an
    incident record): doser emits cycle_*, telemetry burst_*, pumpdrv
    hw_xfer_*, servers name their service in receive events."""
    hints = {
        "cycle_start": "doser", "doser_start": "doser", "burst_start": "telemetry",
        "hw_xfer_start": "pumpdrv",
    }
    for e in trace.events:
        if e.pid in trace.names:
            continue
        if e.kind == "user" and e.name in hints:
            trace.names[e.pid] = hints[e.name]
        elif e.kind == "receive" and e.name:
            svc = e.name.removeprefix("lifeline_")
            trace.names[e.pid] = {"pump": "pumpdrv"}.get(svc, svc)
        elif e.kind == "spawn" and e.name:
            trace.names[int(e.a)] = e.name
