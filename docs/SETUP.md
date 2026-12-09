# Building and running Lifeline on QNX 8.0 (QEMU)

Target: **QNX SDP 8.0**, QNX Neutrino 8.0, **x86_64 QEMU** virtual machine.
Toolchain: `qcc -Vgcc_ntox86_64` (GCC 12 based, shipped with SDP 8.0).
Host used for development: Windows 11 + WSL2 Ubuntu 24.04 (a native Ubuntu
22.04/24.04 host works the same way). macOS hosts are not supported by SDP 8.0.

> Every command below that runs on the QNX VM is marked **(target)**;
> everything else runs on the host.

## 1. Licence and SDK

1. Create a myQNX account at qnx.com and request the free
   **QNX Everywhere** (non-commercial) licence.
2. Install the **QNX Software Center** for Linux inside WSL2, sign in, and
   install **QNX SDP 8.0** to `~/qnx800` (the default). Add the licence when
   it asks.
3. Check the toolchain:
   ```sh
   source ~/qnx800/qnxsdp-env.sh
   qcc -V            # lists gcc_ntox86_64 among the targets
   ```

WSL2 note: QEMU wants KVM. Windows 11 exposes nested virtualisation to WSL2;
check with `ls /dev/kvm`. Without it QEMU still runs, only slower (expect more
timing noise — the contracts still hold, see §5).

## 2. Build

```sh
cd lifeline
source ~/qnx800/qnxsdp-env.sh
make -C target TARGET=qnx            # ARCH=x86_64 is the default
make -C target TARGET=qnx tests
ls target/build/qnx-x86_64/bin       # agentd doser guardian pumpdrv sensor telemetry test_ipc
```

## 3. A QEMU target image

SDP 8.0 ships `mkqnximage`, which builds and boots a ready-made QEMU image:

```sh
mkdir -p ~/qnxvm && cd ~/qnxvm
mkqnximage --type=qemu --arch=x86_64 --run     # see mkqnximage --help for options
```

Log in as `root` on the console and note the VM's address (`ifconfig`). The
rest of this guide calls it `$QNX`, e.g. `export QNX=172.31.1.11`.

The image must include `tracelogger` (it does by default) for kernel traces.

## 4. Deploy and run

```sh
ssh root@$QNX mkdir -p /data/lifeline
scp target/build/qnx-x86_64/bin/* contracts.toml root@$QNX:/data/lifeline/
```

**(target)**:
```sh
cd /data/lifeline
./test_ipc                                   # message passing + inheritance checks
./guardian --contracts=contracts.toml --log=1 &
./agentd --port=7777 &
```

The guardian starts sensor, pumpdrv (`/dev/pump`), doser and telemetry, all
pinned to CPU 0. `cat /dev/pump` shows the driver's status.

On the host:
```sh
pip install -e "host[mcp]"
export LIFELINE_TARGET=$QNX:7777
lifeline status
lifeline demo
lifeline dashboard
claude mcp add lifeline -e LIFELINE_TARGET=$QNX:7777 -- lifeline mcp
```

## 5. What to check on first boot on QNX

The Linux shim is tested in CI; the QNX code paths are written against the
QNX 8.0 APIs but need this first run to confirm them:

| Check | Command | Expected |
|---|---|---|
| IPC and inheritance | **(target)** `./test_ipc` | `PASSED (0 failures)` |
| Resource manager | **(target)** `ls -l /dev/pump; cat /dev/pump` | status text with rate and seq |
| Healthy contracts | `lifeline live` | PASS, p99 well under 2000 µs |
| Thread view | `lifeline threads` | doser `REPLY` blocked on pumpdrv's pid at times |
| Inversion | `lifeline set fixed_priority 1` then `lifeline incidents` | dose_cycle incidents, `investigate` names doser → pumpdrv ← telemetry |
| Kernel trace | `lifeline live --kernel` | `qnx-kernel-trace` analysis, same finding |
| Incident `.kev` | **(target)** `ls /tmp/lifeline/incidents` | `INC-xxxx.json`, `.events.jsonl`, `.kev` |

If the kernel-trace path disagrees, save the raw text
(**(target)** `traceprinter -f /tmp/lifeline/incidents/INC-0001.kev > inc.txt`)
and run `lifeline analyze inc.txt` on the host: the parser reports how many
thread and Lifeline events it recognised.

Timing on QEMU: the 2 ms dose-cycle budget leaves ~1 ms headroom over the
healthy ~0.95 ms cycle. Under TCG (no KVM) raise `dose_cycle.max_us` in
`contracts.toml` if healthy runs report isolated stalls; the analyzer marks
those as `transient_stall` (CPU taken outside the system).
