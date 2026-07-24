#!/usr/bin/env bash
# Run on 172.31.225.157. The server listens on all IPv4 interfaces.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$ROOT"

CONFIG="${COCOSERVE_CLUSTER_CONFIG:-config/cluster_3xmlu100_2xmlu270.env}"
# shellcheck disable=SC1090
source "$CONFIG"

BUILD="${BUILD:-./build}"
PORT="${PORT:-$COCOSERVE_PORT}"
SCHEDULER="${SCHEDULER:-$COCOSERVE_SCHEDULER}"
PROFILER="${PROFILER:-$COCOSERVE_PROFILER}"

echo "[real-server] listen=0.0.0.0:$PORT scheduler=$SCHEDULER"
exec "$BUILD/server_main" "$PORT" "$SCHEDULER" "$PROFILER"

