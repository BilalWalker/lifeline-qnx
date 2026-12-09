#!/bin/bash
# Dev helper: run N seconds and print the dose-cycle latency distribution
# from agentd's cycle history.  latency.sh SECS [guardian args]
set -u
cd "$(dirname "$0")/../target"
make -s all >/dev/null || exit 1
BIN=build/linux-x86_64/bin
export LIFELINE_DIR=/tmp/ll-lat
rm -rf "$LIFELINE_DIR"; mkdir -p "$LIFELINE_DIR"
secs=$1; shift
$BIN/guardian --contracts=../contracts.toml "$@" &
$BIN/agentd --port=7790 2>>"$LIFELINE_DIR/lifeline.log" &
sleep "$secs"
exec 3<>/dev/tcp/127.0.0.1/7790
echo '{"op":"cycles","n":2048}' >&3
read -r resp <&3
pkill -9 -f "$BIN/"
echo "$resp" | tr '[' '\n' | awk -F, 'NF>=6 && $1 ~ /^[0-9]+$/ { lat=$3+0; n++; s+=lat;
    if (lat>max) max=lat; if (lat>1000) a++; if (lat>2000) b++; if (lat>3000) c++; if (lat>5000) d++; }
    END { printf "cycles=%d mean=%.0fus max=%dus  >1ms=%d >2ms=%d >3ms=%d >5ms=%d\n", n, s/n, max, a, b, c, d }'
