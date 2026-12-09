# Codelab: catch a priority inversion in QNX message passing

**QNX 8.0 · x86_64 QEMU · C · about 60 minutes**

On QNX almost everything is a message: a driver is a server, an application
is its client, and `MsgSend()` blocks the client until the server replies.
That makes one question critical for anything real-time: *at what priority
does the server do your work?*

In this codelab you write a 200-line program that answers it, break it with
one flag, watch the damage live with `pidin`, find the exact microseconds in
a kernel trace, and fix it three ways. Then you hand the whole job to an AI
investigator.

Everything here was run on QNX 8.0.0 under QEMU/KVM. The numbers you see are
from those runs; yours will be close.

## What you'll learn

- How `MsgSend` / `MsgReceive` / `MsgReply` work, and why the client blocks
- What **priority inheritance** through message passing is, and what
  `_NTO_CHF_FIXED_PRIORITY` does to it
- How to read thread states (`REPLY`, `READY`, `RUNNING`) with `pidin`
- How to capture a kernel trace with `tracelogger` and read it with
  `traceprinter`, including your own markers from `TraceEvent()`
- Three fixes, and why only one of them is complete
- A trap: pulses carry a priority too

## What you need

- QNX SDP 8.0 (the free **QNX Everywhere** licence) on Linux or WSL2
- A QNX 8.0 x86_64 target you can `ssh` into as root. The quickest is the
  QEMU image from `mkqnximage`; [SETUP.md](SETUP.md) §1 and §3 walk through
  it (`scripts/qnx/vm.sh` boots it and prints its address)
- Basic C and POSIX threads

All the code is in [`codelab/`](../codelab): `inversion.c` and
`timeline.awk`.

```sh
export QNX=172.31.1.41            # your target's address
source ~/qnx800/qnxsdp-env.sh     # your SDP folder
```

---

## 1. The scenario (5 min)

Think of an infusion pump. A high-priority control loop asks a low-priority
pump driver to move the motor, 100 times a second, and must get an answer
within 2 ms. Meanwhile a medium-priority task uploads telemetry in bursts.

`inversion.c` models exactly that, with three threads pinned to one CPU:

| Thread | Priority | Does |
|---|---|---|
| client | 40 | every 10 ms: `MsgSend()` a request, time the reply (budget 2 ms) |
| hog | 20 | every 20 ms: burns the CPU for 6 ms |
| server | 10 | `MsgReceive()`, 800 µs of work, `MsgReply()` |

The question: when the client (40) is waiting on the server (10) and the hog
(20) wakes up, who gets the CPU?

## 2. Message passing in 30 lines (10 min)

Open `codelab/inversion.c`. The server owns a **channel**:

```c
g_chid = ChannelCreate(flags);       /* flags = 0, or _NTO_CHF_FIXED_PRIORITY with -f */
```

and loops receiving on it. `MsgReceive()` returns a receive ID that names the
blocked client; `MsgReply()` unblocks it with an answer:

```c
for (;;) {
    char msg[16];
    int rcvid = MsgReceive(g_chid, msg, sizeof msg, NULL);
    if (rcvid <= 0)
        continue;                       /* pulse or error: ignore */
    int prio = my_prio();               /* 40 if inherited, 10 if fixed */
    MARK("server got request at prio %d", prio);
    spin_us(800);                       /* "talk to the hardware" */
    MsgReply(rcvid, EOK, &prio, sizeof prio);
}
```

The client opens a **connection** to the channel and sends. `MsgSend()` does
not return until the server replies; until then the client is
**REPLY-blocked**:

```c
int coid = ConnectAttach(0, 0, g_chid, _NTO_SIDE_CHANNEL, 0);   /* node 0, pid 0 = this process */
...
if (MsgSend(coid, "req", 4, &server_prio, sizeof server_prio) == -1)
```

Usually client and server are separate processes and the client finds the
server by name (`name_open()`, or `open()` on a resource manager's path).
Keeping them in one process makes this codelab one file; the kernel treats
the message exactly the same.

Two QNX-specific details in the helpers:

- `my_prio()` asks for the thread's **current** priority with
  `pthread_getschedparam()`. On QNX that includes any priority the thread
  inherited, which is how the server reports what it really ran at.
- `pin_to_cpu()` sets a **runmask**: `ThreadCtl(_NTO_TCTL_RUNMASK, 1u << cpu)`.
  All three threads share CPU 0, so priorities alone decide who runs.

## 3. Build and run it (5 min)

```sh
cd codelab
qcc -Vgcc_ntox86_64 -Wall -O2 -o inversion inversion.c
ssh root@$QNX mkdir -p /data/codelab
scp inversion root@$QNX:/data/codelab/
```

On the target (`ssh root@$QNX`):

```
# cd /data/codelab
# ./inversion
pid 1413141, channel default (priority inheritance)
server  tid 2  prio 10
hog     tid 3  prio 20  cpu 0
client  tid 4  prio 40

300 requests: server ran at prio 40..40
reply time  p50 812 us   p99 885 us   max 922 us
late (> 2000 us): 0 of 300  -> all on time
```

The server thread was created at priority **10**, but it handled every
request at **40**. That is **priority inheritance through message passing**,
and it is the QNX default: when a server receives a message, the kernel runs
it at the sender's priority until it replies. The hog (20) never gets in the
way, because the work is done at 40.

> On a virtual machine you may see an odd request at a few ms even here: the
> host took the vCPU away. One in hundreds is QEMU, not your code. The next
> step is different in kind.

## 4. Break it with one flag (5 min)

`-f` creates the channel with `_NTO_CHF_FIXED_PRIORITY`, which tells the
kernel *not* to change the receiving thread's priority:

```
# ./inversion -f
pid 1421333, channel _NTO_CHF_FIXED_PRIORITY (no inheritance)
...
300 requests: server ran at prio 10..10
reply time  p50 821 us   p99 6914 us   max 6987 us
late (> 2000 us): 98 of 300  -> DEADLINE MISSED
```

The median request is still fast. A third of them take **7 ms**, 3.5× the
budget. That is a textbook **priority inversion**: the highest-priority
thread in the system waits for a medium-priority one that has nothing to do
with it. How long it waits is set by the hog's burst, not by the work, so in
a real system it has no upper bound.

Why would anyone set this flag? Some servers want a predictable priority no
matter who calls them, or must not be raised by untrusted clients. It is a
legitimate design choice. It just moves the burden of bounding the delay
onto you.

## 5. Watch it live with pidin (5 min)

Run it for 10 seconds in the background and look at its threads:

```
# ./inversion -f -n 1000 > /dev/null &
# pidin -p inversion
     pid tid name                         prio STATE          Blocked
 1429525   1 ./inversion                   10r JOIN           4
 1429525   2 ./inversion                   10f READY
 1429525   3 ./inversion                   20f RUNNING
 1429525   4 ./inversion                   40f REPLY          1429525
```

Read it bottom-up; this one snapshot is the whole bug:

- tid 4, the **client at 40**, is `REPLY`-blocked on process 1429525 (the
  server; here the same process). It sent a request and is waiting.
- tid 3, the **hog at 20**, is `RUNNING`.
- tid 2, the **server**, is `READY` at **10**: it has the client's message
  and wants the CPU, but 20 beats 10.

(`f` = FIFO scheduling, `r` = round robin. tid 1 is `main()`, waiting in
`pthread_join()`.)

Run `pidin -p inversion` a few times: sometimes everyone sleeps, sometimes
the server is `RUNNING`. A snapshot catches the inversion only when it is in
progress. To see every microsecond, trace the kernel.

## 6. Trace it in the kernel (15 min)

QNX's instrumented kernel can log every scheduling event. `tracelogger`
captures them to a `.kev` file; `traceprinter` (shipped with the SDP) turns
that into text.

`inversion.c` also writes its own markers into the same trace:

```c
TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, 100, "client send 39");
```

so your program's story and the kernel's story share one clock.

Capture 0.3 s while the inversion runs:

```
# ./inversion -f -n 200 > run.txt &
# tracelogger -n 0 -s 0.3 -f /tmp/inv.kev
# head -1 run.txt
pid 2162709, channel _NTO_CHF_FIXED_PRIORITY (no inheritance)
```

(`-s 0.3` stops after 0.3 s; `-n 0` lifts the buffer-count limit so the time
decides.) Copy it to the host and decode it there:

```sh
scp root@$QNX:/tmp/inv.kev .
traceprinter -f inv.kev > inv.txt
grep USREVENT inv.txt | grep -m3 'after [0-9]\{4,\} us'      # requests over 1 ms
```

```
STR:"client reply 41 after 7645 us",
STR:"client reply 46 after 6829 us",
STR:"client reply 53 after 6838 us",
```

The raw text has one event per line, timestamps in CPU cycles. Here is the
start of request 46: your marker, then the kernel call and the message:

```
t:0x2a3b1390e4c CPU:00 USREVENT        :EVENT:100          STR:"client send 46", ...
t:0x2a3b1391d04 CPU:00 KER_CALL        :MSG_SENDV/11       coid:0x40000001 msg[0]:"req" (0x00716572)
t:0x2a3b139282e CPU:00 COMM            :SND_MESSAGE        rcvid:0x00030001 pid:2162709
```

`timeline.awk` keeps only your process and your markers, and converts cycles
to microseconds using the `TRACE_CYCLES_PER_SEC` from the trace header:

```sh
awk -v pid=2162709 -v from="client send 46" -v to="client reply 46 " \
    -f timeline.awk inv.txt
```

```
      +0.0 us  "client send 46"
      +3.1 us  tid 2  READY                          server gets the message...
      +3.5 us  tid 4  REPLY                          client blocks
      +3.7 us  tid 3  RUNNING                        ...but the hog gets the CPU
      +5.3 us  "hog burst start"
   +6017.9 us  "hog burst end"
   +6020.7 us  tid 3  NANOSLEEP
   +6021.0 us  tid 2  RUNNING                        server runs, 6 ms late
   +6026.4 us  "server got request at prio 10"
   +6828.2 us  tid 4  READY                          reply: client unblocked
   +6828.6 us  tid 2  READY
   +6828.8 us  tid 4  RUNNING
   +6831.5 us  "client reply 46 after 6829 us"
```

The message reached the server in 3 µs. The server then sat **READY for
6018 µs** while the hog ran its whole burst, and only then did 800 µs of
work. The trace names the culprit (tid 3), the victim (tid 4) and the
mechanism (the server never rose above 10).

Now capture once more without `-f`. The server runs the moment the client
blocks, at 40, and the hog has to wait:

```
      +0.0 us  "client send 48"
      +4.4 us  tid 4  REPLY
      +4.5 us  tid 2  RUNNING
      +9.8 us  "server got request at prio 40"
    +811.2 us  tid 4  READY
    +812.5 us  tid 2  RECEIVE
    +815.2 us  "client reply 48 after 813 us"
```

## 7. Fix it three ways (10 min)

**Fix 1: let the kernel inherit (remove the flag).**

```
# ./inversion
300 requests: server ran at prio 40..40
reply time  p50 811 us   p99 940 us   max 982 us
late (> 2000 us): 0 of 300  -> all on time
```

**Fix 2: put the hog below the server** (`-H 5`).

```
# ./inversion -f -H 5
300 requests: server ran at prio 10..10
reply time  p50 811 us   p99 1065 us   max 2439 us
late (> 2000 us): 1 of 300  -> DEADLINE MISSED
```

**Fix 3: move the hog to another CPU with a runmask** (`-C 1`).

```
# ./inversion -f -C 1
300 requests: server ran at prio 10..10
reply time  p50 810 us   p99 1123 us   max 2190 us
late (> 2000 us): 2 of 300  -> DEADLINE MISSED
```

Fixes 2 and 3 remove the 7 ms stalls, but look at the server's priority: still
10. The hog was only one of the threads above 10. Any other thread above 10
on that CPU (a driver, the network stack, the process manager) can still get
in front of the work your priority-40 client is waiting for; on a VM the
host can too. That is what the odd request just over budget is a reminder
of, and you can find out which it was with the trace from step 6. Only
inheritance makes the work run at the priority of the thread that needs it. Use fixes 2 and 3 as defence in depth (bulk work below the real-time
island, or on its own CPU or adaptive partition), not instead of fix 1.

## 8. The trap: pulses carry a priority too (5 min)

Inheritance is not limited to messages. A **pulse** (a tiny non-blocking
message, e.g. from a timer) also carries a priority, and receiving it on a
normal channel runs the receiving thread at that priority.

A common periodic-loop pattern is a timer that sends a pulse every 10 ms:

```c
struct sigevent ev;
SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, MY_PULSE_CODE, 0);
timer_create(CLOCK_MONOTONIC, &ev, &timer_id);
```

It reads as "the loop keeps its own priority". In the project this codelab
comes from, a 100 Hz control loop set up exactly this way was seen running at
**55-60 instead of 40** on QNX 8.0 (in its own flight recorder and in the
kernel trace), above components it was meant to sit below. Don't leave the
priority of a periodic pulse to inference; say what you mean:

```c
SIGEV_PULSE_INIT(&ev, coid, 40 /* the loop's own priority */, MY_PULSE_CODE, 0);
```

Whatever priority you think a thread has, check it where it does the work:
`pthread_getschedparam()` inside the handler, or the trace.

## 9. Automate it: timing contracts and an AI investigator (optional, 10 min)

Doing steps 5 and 6 by hand is fine once. **Lifeline**, the project this
codelab comes from, does them continuously: a supervisor checks every
100 Hz cycle against timing contracts in `contracts.toml`, keeps a flight
recorder in shared memory, and on a violation snapshots it together with a
kernel trace. A host-side analyzer turns that into the same explanation you
just worked out, and an MCP server lets an AI assistant investigate, apply
the fix and prove it.

```sh
QNX=$QNX scripts/qnx/deploy.sh               # build first: make -C target TARGET=qnx all tests
pip install -e "host[mcp]"
export LIFELINE_TARGET=$QNX:7777
lifeline demo
```

On QNX 8.0 the demo turns on `_NTO_CHF_FIXED_PRIORITY` for the pump
driver's channel and the analyzer reports, from the kernel trace:

```
[CRITICAL] Priority inversion through message passing: doser → pumpdrv ← telemetry
  In 20 late cycles the doser (prio 40) was REPLY-blocked on pumpdrv, which served
  it at its own prio 10 instead of inheriting 40. telemetry (prio 20) preempted
  pumpdrv for 5978 us in the worst cycle (8132 us vs a 2000 us budget).
```

then applies fix 1 and verifies it: 0 late cycles out of 150. To let Claude
do the investigating:

```sh
claude mcp add lifeline -e LIFELINE_TARGET=$QNX:7777 -- lifeline mcp
```

and ask it why the pump is missing its deadline.

## Recap

- `MsgSend()` blocks the client; the server's priority decides how long.
- By default QNX runs the server at the client's priority: inversion through
  message passing cannot happen. `_NTO_CHF_FIXED_PRIORITY` turns that off.
- `pidin` shows the pattern: client `REPLY`, server `READY` at a low
  priority, something in between `RUNNING`.
- `tracelogger` + `traceprinter` + your own `TraceEvent()` markers show it to
  the microsecond.
- Lower the interferer or isolate it with a runmask as defence in depth; keep
  inheritance for the fix.
- Pulses carry priority too: set it explicitly.

## Going further

- QNX docs: *Getting Started with QNX Neutrino*, chapter on message passing
  (priority inheritance), and the `ChannelCreate()`, `SIGEV_PULSE_INIT()`,
  `tracelogger` and `traceprinter` references.
- Make the server a real resource manager (`/dev/pump` in Lifeline's
  `target/pumpdrv`) and let a shell `cat` it: the same inheritance applies to
  `read()`, because it is a message.
- Run the hog in its own adaptive partition instead of on its own CPU.
