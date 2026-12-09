#!/bin/sh
# Start the guardian (which starts the pump components) and agentd.
# Extra arguments go to the guardian, e.g. --fixed=1 to boot with the bug.
set -eu
mkdir -p "$LIFELINE_DIR"
cd /opt/lifeline
./bin/guardian --contracts=contracts.toml "$@" &
./bin/agentd --port=7777 2>>"$LIFELINE_DIR/lifeline.log" &
echo "Lifeline virtual target up: agentd on tcp/7777, log $LIFELINE_DIR/lifeline.log"
# keep the container alive and stream the log
exec tail -F "$LIFELINE_DIR/lifeline.log"
