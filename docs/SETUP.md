# Building and running Lifeline on QNX 8.0 (QEMU)

Target: **QNX SDP 8.0**, QNX Neutrino 8.0.0, **x86_64 QEMU/KVM** virtual
machine (2 vCPUs, 1 GB, built with `mkqnximage`).
Toolchain: `qcc -Vgcc_ntox86_64` (GCC 12 based, shipped with SDP 8.0).
Host: Windows 11 + WSL2 Ubuntu 24.04. A native Ubuntu 22.04/24.04 host works
the same way. SDP 8.0 has no macOS host.

**Verified on 2026-12-09** with this exact setup: build, `test_ipc`, the
full `lifeline demo`, the thread view, kernel traces and incident `.kev`
files (table in §5).

> Commands that run on the QNX VM are marked **(target)**; everything else
> runs on the host.

## 1. Licence and SDK

1. Create a myQNX account at qnx.com and get the free **QNX Everywhere**
   (non-commercial) licence.
2. Install the **QNX Software Center** for Linux inside WSL2, sign in, and
   install **QNX SDP 8.0** (default `~/qnx800`; this guide calls the folder
   `$QNX_SDP`). Add the licence when it asks.
3. Check the toolchain:
   ```sh
   export QNX_SDP=~/qnx800
   source $QNX_SDP/qnxsdp-env.sh
   qcc -V            # lists gcc_ntox86_64 among the targets
   ```

WSL2: QEMU wants KVM, which Windows 11 exposes to WSL2. Check with
`ls /dev/kvm`. Without it QEMU still runs, only slower and noisier (§5).

## 2. Build

```sh
cd lifeline
make -C target TARGET=qnx all tests  # ARCH=x86_64 is the default
ls target/build/qnx-x86_64/bin       # agentd doser guardian pumpdrv sensor telemetry test_ipc
```

## 3. A QEMU target

One-time host setup (root): QEMU, bridge tools, and the bridge network that
`mkqnximage` expects (`br0`, 172.31.1.0/24, NAT to the host):

```sh
sudo apt install qemu-system-x86 bridge-utils net-tools dnsmasq-base
sudo chmod u+s /usr/lib/qemu/qemu-bridge-helper
sudo bash $QNX_SDP/host/common/mkqnximage/qemu/net.sh \
     /usr/lib/qemu/qemu-bridge-helper /etc/qemu/bridge.conf nat br0
```

On WSL2 the script's own DHCP server can fail with
`dnsmasq: failed to create listening socket ... Address in use`. Start one
bound to the bridge instead (again after every WSL restart, with `net.sh`):

```sh
sudo dnsmasq --interface=br0 --bind-interfaces --except-interface=lo \
     --listen-address=172.31.1.1 --port=0 --dhcp-range=172.31.1.2,172.31.1.254
```

Then build and boot the image (headless, 2 vCPUs, ssh key installed) and get
its address:

```sh
QNX_SDP=$QNX_SDP scripts/qnx/vm.sh        # prints QNX=172.31.1.x
export QNX=172.31.1.41                    # the address it printed
```

`vm.sh` wraps `mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=1G
--ssh-ident=... --run=-h` in `~/qnxvm`; the serial console log is
`~/qnxvm/output/qemu.out`.

## 4. Deploy and run

```sh
QNX=$QNX QNX_SDP=$QNX_SDP scripts/qnx/deploy.sh
```

This copies the binaries, `contracts.toml` and the SDK's `traceprinter`
(not in the default image; needed for kernel traces) to `/data/lifeline`,
runs `test_ipc`, then starts the system. By hand, **(target)**:

```sh
cd /data/lifeline && export PATH=/data/lifeline:$PATH
./test_ipc                                   # message passing + inheritance checks
./guardian --contracts=contracts.toml --log=1 &
./agentd --port=7777 &
cat /dev/pump
```

The guardian starts sensor, pumpdrv (`/dev/pump`), doser and telemetry, all
pinned to CPU 0.

On the host:
```sh
pip install -e "host[mcp]"
export LIFELINE_TARGET=$QNX:7777
lifeline status
lifeline demo
lifeline dashboard
claude mcp add lifeline -e LIFELINE_TARGET=$QNX:7777 -- lifeline mcp
```

### From Windows (VM inside WSL2)

The QEMU bridge lives inside WSL2, so Windows programs cannot reach `$QNX`
directly. Run the host tools inside WSL; Ubuntu 24.04 wants them in a venv:

```sh
python3 -m venv ~/llvenv
~/llvenv/bin/pip install -e "host[mcp]"
```

- **Dashboard:** start it in WSL
  (`~/llvenv/bin/lifeline --target $QNX:7777 dashboard`) and open
  `http://localhost:8077` in the Windows browser; WSL2 forwards localhost.
- **Claude Code / Claude Desktop on Windows:** let the MCP client start the
  server through `wsl`. Use the full path, since `~` is not expanded:

  ```powershell
  claude mcp add lifeline -- wsl -d Ubuntu-24.04 -- env LIFELINE_TARGET=172.31.1.41:7777 /home/<you>/llvenv/bin/lifeline mcp
  ```

  or in `claude_desktop_config.json`:

  ```json
  {
    "mcpServers": {
      "lifeline": {
        "command": "wsl",
        "args": ["-d", "Ubuntu-24.04", "--", "env", "LIFELINE_TARGET=172.31.1.41:7777",
                 "/home/<you>/llvenv/bin/lifeline", "mcp"]
      }
    }
  }
  ```

Both verified: the browser on Windows drove the dashboard against QNX, and
an MCP client on Windows started the server this way and listed all 11
tools.

## 5. Checks on QNX

All of these passed on QNX 8.0.0 x86_64 under QEMU/KVM:

| Check | Command | Result seen |
|---|---|---|
| IPC and inheritance | **(target)** `./test_ipc` | `PASSED (0 failures)`: server ran at the client's 40; with `_NTO_CHF_FIXED_PRIORITY` it stayed at 10 |
| Resource manager | **(target)** `cat /dev/pump` | `rate_ml_h=121.38 delivered_ml=0.103 alarm=0 fixed_priority=0` |
| Healthy contracts | `lifeline status` | all PASS, p50 945 µs, p99 1153 µs (budget 2000) |
| Crash isolation | `lifeline kill doser` | back in 16 ms from its checkpoint |
| Thread view | `lifeline threads` with `fixed_priority 1` | `doser prio 40 REPLY -> blocked on pumpdrv`, pumpdrv READY at 10, telemetry RUNNING at 20 |
| Inversion | `lifeline demo` | incident caught, analyzer names doser → pumpdrv ← telemetry, fix verified: 0 late of 150 |
| Kernel trace | `lifeline live --kernel` | `qnx-kernel-trace` analysis; same finding from the kernel's own READY/REPLY states |
| Incident files | **(target)** `ls /tmp/lifeline/incidents` | `INC-0001.json`, `.events.jsonl`, `.kev` |

A real kernel-trace capture of the inversion is kept as a test fixture
(`host/tests/fixtures/qnx_inversion.traceprinter.txt.gz`). To analyze one
yourself, **(target)** `traceprinter -f /tmp/lifeline/incidents/INC-0001.kev
> inc.txt`, copy it over and run `lifeline analyze inc.txt`: the parser
reports how many thread and Lifeline events it recognised.

Timing on QEMU: the 2 ms dose-cycle budget leaves ~1 ms headroom over the
healthy ~1 ms cycle. Host load can still steal the vCPU for a few ms; the
analyzer reports those as `transient_stall` (CPU taken outside the system),
not as a bug in the design. Under TCG (no KVM) raise `dose_cycle.max_us` in
`contracts.toml`.

those as `transient_stall` (CPU taken outside the system).
