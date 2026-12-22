#!/bin/bash
# Runs the test driver for N seconds in the host container: tools/host/run-host.sh <seconds> [env VAR=value ...]
# The run folder is build/run (dayto2pe.zip, daytona2.zip, scud.zip, ui/); frames land in build/run/frames when SR_DUMP=<n> is set.
set -uo pipefail
HERE=$(cd "$(dirname "$0")/../.." && pwd)
SECS=${1:-20}; shift || true
docker run --rm -v "$HERE/build/host":/host:ro -v "$HERE/build/run":/run-game -e SR_DUMP=${SR_DUMP:-0} "$@" daytona2-run bash -c "
mkdir -p /tmp/sr_frames; cd /run-game
timeout -s KILL $SECS /host/sr_host /run-game 2>&1 | tail -n \${SR_TAIL:-120}
rc=\${PIPESTATUS[0]}; echo \"[run] exit \$rc\"
mkdir -p /run-game/frames; cp /tmp/sr_frames/* /run-game/frames/ 2>/dev/null; true"
