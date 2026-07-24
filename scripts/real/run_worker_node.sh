#!/usr/bin/env bash
# Run on each MLU node:
#   172.31.225.157: run_worker_node.sh mlu100 3
#   172.31.225.193: run_worker_node.sh mlu270 2

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$ROOT"

CONFIG="${COCOSERVE_CLUSTER_CONFIG:-config/cluster_3xmlu100_2xmlu270.env}"
# shellcheck disable=SC1090
source "$CONFIG"

DEVICE_TYPE="${1:?usage: run_worker_node.sh <mlu100|mlu270> <device_count>}"
DEVICE_COUNT="${2:?usage: run_worker_node.sh <mlu100|mlu270> <device_count>}"
BUILD="${BUILD:-./build}"
SERVER_HOST="${SERVER_HOST:-$COCOSERVE_SERVER_HOST}"
PORT="${PORT:-$COCOSERVE_PORT}"
PROFILER="${PROFILER:-$COCOSERVE_PROFILER}"
BACKEND="${COCOSERVE_BACKEND:-external}"
MLU_RUNNER="${COCOSERVE_MLU_RUNNER:-}"
WORKER_NAME="${COCOSERVE_WORKER_NAME:-$(hostname)}"

"$SCRIPT_DIR/preflight_node.sh" "$DEVICE_TYPE" "$DEVICE_COUNT" "$BACKEND"

echo "[real-worker] node=$WORKER_NAME server=$SERVER_HOST:$PORT device=${DEVICE_TYPE}x${DEVICE_COUNT} backend=$BACKEND"
exec "$BUILD/worker_main" \
    "$SERVER_HOST" "$PORT" "$DEVICE_TYPE" "$DEVICE_COUNT" \
    "$PROFILER" "$BACKEND" "$MLU_RUNNER" "$WORKER_NAME"

