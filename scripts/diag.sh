#!/bin/sh
# Dev helper: run the system for N seconds and print every incident with the
# flight-recorder events of the offending cycle.  diag.sh SECS [guardian args]
set -u
cd "$(dirname "$0")/../target"
make -s all >/dev/null || exit 1
BIN=build/linux-x86_64/bin
export LIFELINE_DIR=/tmp/ll-diag
rm -rf "$LIFELINE_DIR"; mkdir -p "$LIFELINE_DIR"
secs=$1; shift
$BIN/guardian --contracts=../contracts.toml "$@" &
sleep "$secs"
kill $! ; pkill -9 -f "$BIN/" ; sleep 0.3
grep -E "INCIDENT|HUNG|CRASH|warning" "$LIFELINE_DIR/lifeline.log"
for j in "$LIFELINE_DIR"/incidents/*.json; do
    [ -f "$j" ] || continue
    seq=$(sed 's/.*"cycle_seq":\([0-9]*\).*/\1/' "$j")
    echo "--- $(basename "$j") cycle $seq"
    ev="${j%.json}.events.jsonl"
    t0=$(grep "\"name\":\"cycle_start\",\"a\":$seq," "$ev" | sed 's/{"t":\([0-9]*\).*/\1/')
    awk -v t0="$t0" -F'[:,]' '{ t=$2; if (t >= t0-2000000 && t <= t0+8000000) printf "%+9.3f ms %s\n", (t-t0)/1e6, $0 }' "$ev" | cut -c1-170
done
