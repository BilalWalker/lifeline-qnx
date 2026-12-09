#!/bin/bash
# Build and boot a QNX 8.0 x86_64 QEMU image (headless) and print its IP.
#   QNX_SDP=~/qnx800 scripts/qnx/vm.sh
# First time only, QEMU bridge networking needs root: see docs/SETUP.md §3.
set -eu
QNX_SDP=${QNX_SDP:-$HOME/qnx800}
VMDIR=${VMDIR:-$HOME/qnxvm}
KEY=${KEY:-$HOME/.ssh/qnxvm_ed25519}
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null
[ -f "$KEY" ] || ssh-keygen -q -t ed25519 -N '' -C qnxvm -f "$KEY"
mkdir -p "$VMDIR" && cd "$VMDIR"
# The backgrounded QEMU inherits our stdout, so send it to a log: a pipe
# reading this script's output would otherwise never see EOF. setsid keeps
# it alive (no SIGHUP) when the shell that started it exits.
if ! setsid mkqnximage --noprompt --type=qemu --arch=x86_64 --cpu=2 --ram=1G \
        --ssh-ident="$KEY.pub" --hostname=lifeline --data-size=200 --run=-h \
        </dev/null >"$VMDIR/vm.log" 2>&1; then
    tail -20 "$VMDIR/vm.log" >&2
    exit 1
fi
for _ in $(seq 30); do
    ip=$(mkqnximage --getip 2>/dev/null | tail -1)
    [[ $ip =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]] && { echo "QNX=$ip"; exit 0; }
    sleep 2
done
echo "VM started but no IP yet; try: mkqnximage --getip (in $VMDIR)" >&2
exit 1
