#!/usr/bin/env bash
# Fast, local simulation of the production 3×MLU100 + 2×MLU270 topology.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$ROOT"

BUILD="${BUILD:-./build}"
TASK_NUM="${TASK_NUM:-200}"
SLO_MS="${SLO_MS:-250}"
SCHED_IDS="${SCHED_IDS:-4}"

if [[ ! -x "$BUILD/server_main" || ! -x "$BUILD/worker_main" ||
      ! -x "$BUILD/client_main" ]]; then
    python3 artifact.py build
fi

echo "[simulator-quick] topology=3xmlu100+2xmlu270 tasks=$TASK_NUM slo=${SLO_MS}ms"
exec env \
    BUILD="$BUILD" \
    SCHED_IDS="$SCHED_IDS" \
    SLEEP_START="${SLEEP_START:-0.25}" \
    COMPARISON_OUT="${COMPARISON_OUT:-results/quick/two_node_simulator.csv}" \
    bash scripts/run_benchmark.sh \
    2 mlu100 3 mlu270 2 "$SLO_MS" "$TASK_NUM" 1

