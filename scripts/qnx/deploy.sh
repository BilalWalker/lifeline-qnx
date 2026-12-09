#!/bin/bash
# Copy the QNX build to the VM, start Lifeline there, and run test_ipc first.
#   make -C target TARGET=qnx all tests
#   QNX=172.31.1.41 scripts/qnx/deploy.sh
set -eu
: "${QNX:?set QNX to the IP address of the QNX target}"
QNX_SDP=${QNX_SDP:-$HOME/qnx800}
KEY=${KEY:-$HOME/.ssh/qnxvm_ed25519}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BIN="$ROOT/target/build/qnx-x86_64/bin"
OPTS=(-i "$KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=10)
on_target() { ssh "${OPTS[@]}" "root@$QNX" "$@"; }

[ -x "$BIN/guardian" ] || { echo "build first: make -C target TARGET=qnx all tests" >&2; exit 1; }
on_target 'slay -f guardian agentd sensor pumpdrv doser telemetry >/dev/null 2>&1; sleep 1; mkdir -p /data/lifeline'
# traceprinter is not in the default image; agentd needs it for kernel traces
scp -q "${OPTS[@]}" "$BIN"/* "$ROOT/contracts.toml" \
    "$QNX_SDP/target/qnx/x86_64/usr/bin/traceprinter" "root@$QNX:/data/lifeline/"
on_target 'cd /data/lifeline && ./test_ipc 2>&1 | grep -E "^  (ok|FAIL)|PASSED|FAILED"'
on_target 'rm -rf /tmp/lifeline; cd /data/lifeline && export PATH=/data/lifeline:$PATH &&
    (nohup ./guardian --contracts=contracts.toml --log=1 >/dev/null 2>&1 &); sleep 1;
    (nohup ./agentd --port=7777 >/tmp/agentd.log 2>&1 &); sleep 2; cat /dev/pump'
echo "Lifeline running on QNX at $QNX: export LIFELINE_TARGET=$QNX:7777"
