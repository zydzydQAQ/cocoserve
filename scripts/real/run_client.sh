#!/usr/bin/env bash
# Run on 172.31.225.157 after all five workers have registered.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$ROOT"

CONFIG="${COCOSERVE_CLUSTER_CONFIG:-config/cluster_3xmlu100_2xmlu270.env}"
# shellcheck disable=SC1090
source "$CONFIG"

BUILD="${BUILD:-./build}"
SERVER_HOST="${SERVER_HOST:-$COCOSERVE_SERVER_HOST}"
PORT="${PORT:-$COCOSERVE_PORT}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLO_MS="${SLO_MS:-250}"
TASK_NUM="${TASK_NUM:-200}"
SEND_METHOD="${SEND_METHOD:-1}"
WORKLOAD_CSV="${WORKLOAD_CSV:-inputs/generated_workloads/poisson/maf_peak30_2k.csv}"

echo "[real-client] server=$SERVER_HOST:$PORT tasks=$TASK_NUM slo=${SLO_MS}ms send_method=$SEND_METHOD"
exec "$BUILD/client_main" \
    "$SERVER_HOST" "$PORT" "$IMAGE_PATH" "$SLO_MS" \
    "$TASK_NUM" "$SEND_METHOD" "$WORKLOAD_CSV"

