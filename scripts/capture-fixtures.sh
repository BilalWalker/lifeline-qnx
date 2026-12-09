#!/bin/bash
# Record real flight-recorder data from the Linux shim as analyzer test
# fixtures: one incident with inheritance off, one healthy live dump.
set -eu
cd "$(dirname "$0")/../target"
make -s all >/dev/null
BIN=build/linux-x86_64/bin
OUT=../host/tests/fixtures
mkdir -p "$OUT"
export LIFELINE_DIR=/tmp/ll-fix

ask() { exec 3<>/dev/tcp/127.0.0.1/7791; echo "$1" >&3; read -r r <&3; exec 3>&-; echo "$r"; }

rm -rf "$LIFELINE_DIR"; mkdir -p "$LIFELINE_DIR"
$BIN/guardian --contracts=../contracts.toml --fixed=1 & sleep 3
pkill -9 -f "$BIN/" || true; sleep 0.3
inc=$(ls "$LIFELINE_DIR"/incidents/*.json | head -1)
cp "$inc" "$OUT/inversion.incident.json"
cp "${inc%.json}.events.jsonl" "$OUT/inversion.events.jsonl"

rm -rf "$LIFELINE_DIR"; mkdir -p "$LIFELINE_DIR"
$BIN/guardian --contracts=../contracts.toml --fixed=0 &
$BIN/agentd --port=7791 2>/dev/null & sleep 3
ask '{"op":"flight","ms":400}' > "$OUT/healthy.flight.json"
ask '{"op":"overview"}' > "$OUT/healthy.overview.json"
ask '{"op":"threads"}' > "$OUT/healthy.threads.json"
pkill -9 -f "$BIN/" || true
ls -la "$OUT"
