# Lifeline — architecture

Lifeline is a self-healing infusion-pump controller for QNX 8.0 with
**timing contracts**, an always-on **flight recorder**, and an **AI incident
investigator** that talks to the live target over MCP.

The thesis: on a safety-critical real-time system, "it crashed" is the easy
failure. QNX's microkernel already makes crashes survivable. The hard failure
is *"it was late"* — a control loop that silently misses its deadline because
of a scheduling interaction nobody can see. Lifeline makes timing a
first-class, machine-checked contract, records the evidence the instant a
contract breaks, and hands that evidence to an AI that can explain the root
cause in QNX terms and verify a fix on the running system.

```
                          QNX 8.0 target (QEMU / RPi4)
 ┌───────────────────────────────────────────────────────────────────────┐
 │  CPU0 "pump island" (runmask)                                         │
 │                                                                       │
 │   timer pulse 100 Hz                                                  │
 │        │                                                              │
 │   ┌────▼────┐ MsgSend  ┌─────────┐                                    │
 │   │  doser  ├─────────►│ sensor  │  flow / pressure simulation        │
 │   │ prio 40 │          │ prio 30 │                                    │
 │   │         │ write()  ┌─────────┴──────┐                             │
 │   │         ├─────────►│ /dev/pump      │  resource manager           │
 │   └────┬────┘          │ pumpdrv prio 10│  ("SPI" transaction ~0.8ms) │
 │        │               └────────────────┘                             │
 │        │ heartbeat pulses        ┌───────────┐                        │
 │        │                         │ telemetry │  cloud uploader,       │
 │        │                         │ prio 20   │  bursty CPU (the       │
 │        ▼                         └───────────┘  antagonist)           │
 │   ┌──────────┐  spawn / restart / checkpoint / contract monitor       │
 │   │ guardian │──────────► incident  ──► flight-recorder snapshot      │
 │   │ prio 60  │                        (app ring + kernel trace)       │
 │   └──────────┘                                                        │
 │                                                                       │
 │   shared memory: /lifeline_state (checkpoint, stats, config)          │
 │                  /lifeline_trace (lock-free event ring)               │
 │                                                                       │
 │   ┌──────────┐ TCP 7777, JSON lines                                   │
 │   │ agentd   │ overview · threads · logs · incidents · flight dump    │
 │   │          │ kernel trace capture · restart · set · fault inject    │
 │   └────┬─────┘                                                        │
 └────────┼──────────────────────────────────────────────────────────────┘
          │
 ┌────────▼──────────────────────────── host (Windows / Linux / macOS) ──┐
 │  lifeline (Python)                                                    │
 │   ├─ trace/    traceprinter parser + app-ring parser → event model    │
 │   ├─ analyzer  thread-state timelines, blocking chains, priority      │
 │   │            inversion detector, contract checker                   │
 │   ├─ mcp       MCP server: the AI's hands and eyes on the target      │
 │   ├─ dashboard live web UI (SSE)                                      │
 │   └─ cli       `lifeline check` for CI, `lifeline analyze`, ...       │
 └───────────────────────────────────────────────────────────────────────┘
          │ MCP (stdio)
     Claude / any MCP client
```

## Components (target, C)

| Component | QNX features used | Role |
|---|---|---|
| `sensor`   | `name_attach`, `MsgReceive/MsgReply` | Simulated flow + line pressure; fault injection (occlusion). |
| `pumpdrv`  | resource manager (`/dev/pump`), custom dispatch channel | The "hardware" driver. `write()` sets rate, `cat /dev/pump` shows status. |
| `doser`    | `timer_create` + `SIGEV_PULSE`, `MsgSend`, `ClockCycles` | 100 Hz control loop. Bumpless restart from checkpoint. |
| `telemetry`| plain POSIX | Bursty medium-priority CPU load. |
| `guardian` | `posix_spawn`, pulses, runmask, `TraceEvent` | Supervisor: heartbeats, restart, checkpoint, contract monitor, flight recorder. |
| `agentd`   | `/proc` + `devctl(DCMD_PROC_*)`, `slog2`, `tracelogger` | Remote introspection + control for the host. |

## The bug Lifeline exists to catch

QNX message passing has **priority inheritance**: when a priority-40 client
sends to a server, the receiving server thread runs at priority 40 until it
replies. That is what makes client/server designs safe on QNX.

A channel created with `_NTO_CHF_FIXED_PRIORITY` turns that off. If the pump
driver's channel has it, the priority-10 driver keeps running at priority 10
while it serves the priority-40 doser — and the priority-20 telemetry burst
preempts it. The doser sits REPLY-blocked for the whole burst: a classic
unbounded priority inversion, but through message passing rather than a mutex
(QNX mutexes inherit priority by default, so the textbook mutex version does
not happen here — this one does).

Lifeline ships with this flag as a live-toggleable option
(`pumpdrv.fixed_priority`). The demo turns it on, the dose-cycle contract
breaks, the guardian snapshots the evidence, and the AI investigator walks the
blocking chain `doser —REPLY→ pumpdrv —READY, preempted by→ telemetry`,
names the missing inheritance, applies the fix through the agent, and verifies
the contract is green again.

## Timing contracts

`contracts.toml` is the single source of truth, read by both the on-target
guardian (cheap online checks every 100 ms) and the host analyzer (deep
checks on traces, also usable in CI):

```toml
[dose_cycle]            # sensor read + control + pump write
max_us = 2000

[dose_period]           # 100 Hz loop
period_us = 10000
max_jitter_us = 1000

[restart]               # guardian restart of a crashed component
max_us = 50000
```

## Portability layer

Everything QNX-specific sits behind `target/common/ll_ipc.h`:

* **QNX build** (`qcc`, `make TARGET=qnx`) maps 1:1 onto `name_attach`,
  `MsgSend`, `MsgReceive`, `MsgReply`, `MsgSendPulse`, `ChannelCreate`.
* **Linux shim** (`make TARGET=linux`) emulates the same semantics over
  `AF_UNIX SOCK_SEQPACKET` sockets — *including* priority inheritance (the
  server boosts itself to the client's priority unless the channel is
  fixed-priority). It exists so the whole system can be developed, tested in
  CI and demoed in Docker without a QNX license; QNX is the real target.

## Event model (analysis)

Both trace sources normalise into one event stream:

| kind    | fields |
|---|---|
| `proc`  | pid, name |
| `run`   | t, cpu, pid, tid, prio — thread starts running on a CPU |
| `state` | t, pid, tid, state (`READY`, `SEND`, `REPLY`, `RECEIVE`, `NANOSLEEP`, ...), prio |
| `send` / `receive` / `reply` | t, pid, tid, peer pid/tid, prio |
| `user`  | t, pid, tid, name, args — e.g. `cycle_start`, `cycle_end` |

The analyzer builds per-thread state timelines, finds contract violations
from `user` markers, then explains each violation by walking
who-was-blocked-on-whom and who-held-the-CPU during the window.
