# Lifeline

**A self-healing infusion-pump controller for QNX 8.0 — with timing
contracts, an always-on flight recorder, and an AI incident investigator that
debugs the live target over MCP.**

> QNX already makes crashes survivable. Lifeline goes after the failure that
> is harder to see: the control loop that is *late*.

![Lifeline dashboard on QNX 8.0: the dose loop meets its 2 ms contract, then priority inheritance is switched off and every cycle that collides with telemetry's burst takes about 7 ms](docs/img/dashboard-inversion.png)

A crash is loud: the process dies, the guardian restarts it in ~20 ms, the
dose controller resumes from its checkpoint. Lateness is quiet. A 100 Hz
insulin or heparin loop that sometimes takes 7 ms instead of 1 ms still
"works" on the bench — until the day the line occludes and the controller
reacts a cycle too late.

Lifeline makes timing a first-class, checked property of the system:

1. **Timing contracts** (`contracts.toml`) — "every dose cycle completes in
   2 ms", "the loop starts every 10 ms ± 3 ms", "a crashed component is back
   in 50 ms". The guardian checks them on the target every 100 ms.
2. **Flight recorder** — every component logs message-passing events
   (MsgSend / MsgReceive / MsgReply, priority changes, hardware transfers)
   into a lock-free shared-memory ring, mirrored into the QNX kernel trace.
   Every miss is counted; a contract missed repeatedly (by default twice
   within a second, `incident_after`) freezes the window around it into an
   incident with a kernel trace.
3. **Analyzer** — rebuilds each dose cycle's MsgSend chain, checks at which
   priority every server ran, and asks *who held the CPU* while the client
   waited. It names the bug with numbers:
   ```
   [CRITICAL] Priority inversion through message passing: doser → pumpdrv ← telemetry
     In 26 late cycles the doser (prio 40) was REPLY-blocked on pumpdrv, which
     served it at its own prio 10 instead of inheriting 40. telemetry (prio 20)
     preempted pumpdrv for 6003 us in the worst cycle (7042 us vs a 2000 us budget).
     fix 1: Recreate pumpdrv's channel without _NTO_CHF_FIXED_PRIORITY ...
   ```
4. **AI investigator over MCP** — Claude (or any MCP client) gets tools to
   read the live system, investigate incidents, capture kernel traces, and
   apply whitelisted fixes. `apply_fix` measures the contracts before and
   after: the AI has to *prove* a fix, not claim one.
5. **Live dashboard and CI gate** — `lifeline dashboard` shows the loop's
   latency against its contract in real time with fault-injection buttons;
   `lifeline check capture.jsonl` fails a CI build when a recorded run breaks
   a contract.

![Clicking an incident runs the analyzer on its flight-recorder window: it names the priority inversion, shows the worst cycle step by step and offers the fix](docs/img/dashboard-investigation.png)

Both screenshots are from the dashboard running against QNX 8.0 in a VM.

## The system

```
                      ┌──────────── guardian (prio 60) ────────────┐
                      │ spawns · heartbeats · contracts · incidents │
                      └───────┬───────────────────────┬────────────┘
                              │ posix_spawn / pulses  │
   ┌──────────┐ MsgSend ┌─────┴────┐ write /dev/pump ┌┴─────────┐   ┌───────────┐
   │ sensor   │◄────────┤  doser   ├────────────────►│ pumpdrv  │   │ telemetry │
   │ prio 30  │         │ prio 40  │  (resource mgr) │ prio 10  │   │ prio 20   │
   └──────────┘         │ 100 Hz PI│                 │ +inherits│   │ bursty    │
                        └──────────┘                 └──────────┘   └───────────┘
            all on CPU 0 (runmask) · shared memory: state, checkpoint, flight ring
                                    │
                         agentd (tcp/7777, JSON lines)
                                    │
            host: lifeline CLI · dashboard · MCP server ── Claude
```

The demo bug is real QNX behaviour: message passing floats a server to its
client's priority. Create the pump driver's channel with
`_NTO_CHF_FIXED_PRIORITY` and the driver serves the prio-40 dose loop at its
own prio 10 — so the prio-20 telemetry uploader preempts it, and the dose
loop waits for telemetry's whole burst. Details in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Try it in two minutes (no QNX license needed)

The same code builds against a small Linux shim that emulates QNX message
passing, priority inheritance and pulses with `SCHED_FIFO`, so everything
except the QNX-specific paths runs in Docker:

```sh
docker build -f docker/Dockerfile -t lifeline-target .
docker run -d --name lifeline -p 7777:7777 --cap-add SYS_NICE --ulimit rtprio=99 lifeline-target

pip install -e "host[mcp]"
lifeline demo          # healthy → crash recovery → inversion → incident → root cause → fix → proof
lifeline dashboard     # http://127.0.0.1:8077
```

## On QNX 8.0

The real target is QNX Neutrino 8.0 on an x86_64 QEMU VM (the hackathon's
QEMU target). Toolchain: QNX SDP 8.0 `qcc -Vgcc_ntox86_64`.

```sh
source ~/qnx800/qnxsdp-env.sh
make -C target TARGET=qnx          # → target/build/qnx-x86_64/bin
```

Deploying, booting the QEMU image and running it: **[docs/SETUP.md](docs/SETUP.md)**.

New to QNX message passing? **[docs/CODELAB.md](docs/CODELAB.md)** is a
60-minute codelab: write a 200-line program, cause a priority inversion with
`_NTO_CHF_FIXED_PRIORITY`, catch it with `pidin` and a kernel trace, and fix it.

On QNX the components use the real primitives: `name_attach` channels,
`MsgSend`/`MsgReceive`/`MsgReply`, `MsgSendPulse` heartbeats,
timer pulses for the 100 Hz loop, a `/dev/pump` **resource manager**,
`ThreadCtl(_NTO_TCTL_RUNMASK)`, `devctl(DCMD_PROC_TIDSTATUS)` for thread
state and who a thread is blocked on, and `tracelogger` for kernel traces
captured with every incident.

## Use it from Claude

```sh
claude mcp add lifeline -e LIFELINE_TARGET=127.0.0.1:7777 -- lifeline mcp
```

Then ask: *"The pump raised an incident. Investigate it, fix it, and prove
the fix."* The `investigate` prompt walks the model through overview →
incident analysis → `apply_fix` (with before/after contracts) → post-mortem.

Tools: `system_overview`, `list_threads`, `read_logs`, `list_incidents`,
`investigate_incident`, `capture_and_analyze`, `check_contracts`,
`apply_fix`, `restart_component`, `inject_fault`, `write_incident_report`.

## Repository

| Path | What |
|---|---|
| `target/` | C components, QNX and Linux-shim IPC layers, Makefile, tests |
| `host/` | Python package `lifeline`: analyzer, traceprinter parser, CLI, MCP server, dashboard |
| `contracts.toml` | Timing contracts, read by the guardian (C) and the analyzer (Python) |
| `docker/` | Virtual target |
| `scripts/` | Smoke test, fixture capture, dev helpers; `qnx/vm.sh` and `qnx/deploy.sh` boot a QNX 8.0 QEMU target and deploy to it |
| `codelab/` | The codelab's program (`inversion.c`) and trace helper (`timeline.awk`) |
| `docs/` | Architecture, QNX setup, codelab |

Tests: `make -C target tests` + `test_ipc` (round trip, priority
inheritance, down-float, fixed priority, pulses, flight recorder),
`scripts/smoke.sh` (healthy, injected inversion, crash recovery),
`pytest host/tests`. CI runs all of them plus the end-to-end demo.

## Not a medical device

Lifeline is a demonstration of real-time systems engineering on QNX. It is
not certified, not validated, and must never control a real pump.

## License

MIT — see [LICENSE](LICENSE).
