#!/bin/sh
# Smoke test of the full target system on the Linux shim.
#   1. healthy run (priority inheritance on): expect no dose_cycle incident
#   2. fixed-priority pump driver: expect a dose_cycle incident + flight dump
#   3. kill -9 the doser: expect a restart within the restart contract
# Needs SCHED_FIFO: run as root or in Docker with --cap-add SYS_NICE.
set -eu
cd "$(dirname "$0")/../target"
make -s all >/dev/null
BIN=build/linux-x86_64/bin
export LIFELINE_DIR=/tmp/ll-smoke
rm -rf "$LIFELINE_DIR"; mkdir -p "$LIFELINE_DIR"

fail=0
run() { # $1 = seconds, rest = guardian args
    secs=$1; shift
    $BIN/guardian --contracts=../contracts.toml "$@" &
    gpid=$!
    sleep "$secs"
}
stop() { kill "$gpid" 2>/dev/null; pkill -9 -f "$BIN/" 2>/dev/null || true; sleep 0.3; }

echo "== 1. healthy (inheritance on)"
run 3 --fixed=0
stop
n=$(ls "$LIFELINE_DIR"/incidents/*.json 2>/dev/null | wc -l)
grep -E "dose loop up|INCIDENT|HUNG|CRASH" "$LIFELINE_DIR/lifeline.log" || true
if [ "$n" -eq 0 ]; then echo "  ok   no incidents"; else echo "  FAIL $n incident(s) while healthy"; fail=1; fi

echo "== 2. fixed-priority pump driver (inheritance off)"
: > "$LIFELINE_DIR/lifeline.log"
run 3 --fixed=1
stop
grep -E "INCIDENT|recorded" "$LIFELINE_DIR/lifeline.log" || true
inc=$(ls "$LIFELINE_DIR"/incidents/*.json 2>/dev/null | head -1 || true)
if [ -n "$inc" ]; then
    echo "  ok   incident: $(cat "$inc")"
    echo "  ok   flight events: $(wc -l < "${inc%.json}.events.jsonl")"
else
    echo "  FAIL no incident with inheritance off"; fail=1
fi

echo "== 3. crash the doser"
rm -f "$LIFELINE_DIR"/incidents/*
: > "$LIFELINE_DIR/lifeline.log"
run 1.5 --fixed=0
pkill -9 -x doser || pkill -9 -f "$BIN/doser"
sleep 1
stop
grep -E "CRASHED|back in|resuming" "$LIFELINE_DIR/lifeline.log" || true
if grep -q "doser back in" "$LIFELINE_DIR/lifeline.log"; then echo "  ok   doser restarted"; else echo "  FAIL doser not restarted"; fail=1; fi

[ $fail -eq 0 ] && echo "SMOKE PASSED" || echo "SMOKE FAILED"
exit $fail
