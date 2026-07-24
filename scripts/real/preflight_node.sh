#!/usr/bin/env bash
# Validate a CocoServe worker node without changing the host.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$ROOT"

DEVICE_TYPE="${1:?usage: preflight_node.sh <mlu100|mlu270> <device_count> [simulator|external]}"
DEVICE_COUNT="${2:?usage: preflight_node.sh <mlu100|mlu270> <device_count> [simulator|external]}"
BACKEND="${3:-external}"
BUILD="${BUILD:-./build}"

case "$DEVICE_TYPE" in
    mlu100|mlu270) ;;
    *) echo "ERROR: unsupported device type: $DEVICE_TYPE" >&2; exit 2 ;;
esac

case "$BACKEND" in
    simulator|external) ;;
    *) echo "ERROR: backend must be simulator or external" >&2; exit 2 ;;
esac

for tool in bash awk grep sed; do
    command -v "$tool" >/dev/null ||
        { echo "ERROR: required tool not found: $tool" >&2; exit 2; }
done

for binary in server_main worker_main client_main; do
    [[ -x "$BUILD/$binary" ]] ||
        { echo "ERROR: $BUILD/$binary is missing; build CocoServe first" >&2; exit 2; }
done

[[ -r "${PROFILER:-config/profiler.csv}" ]] ||
    { echo "ERROR: profiler CSV is not readable" >&2; exit 2; }

if [[ "$BACKEND" == "external" ]]; then
    MLU_RUNNER="${COCOSERVE_MLU_RUNNER:-}"
    [[ -n "$MLU_RUNNER" ]] ||
        { echo "ERROR: set COCOSERVE_MLU_RUNNER to the real inference executable" >&2; exit 2; }

    if [[ "$MLU_RUNNER" == *.py ]]; then
        command -v python3 >/dev/null ||
            { echo "ERROR: a Python runner requires python3" >&2; exit 2; }
        [[ -r "$MLU_RUNNER" ]] ||
            { echo "ERROR: Python MLU runner is not readable: $MLU_RUNNER" >&2; exit 2; }
        if [[ "$(basename "$MLU_RUNNER")" == "tensorflow_mlu_runner.py" ]]; then
            MLU_MANIFEST="${COCOSERVE_MLU_MODEL_MANIFEST:-}"
            [[ -n "$MLU_MANIFEST" && -r "$MLU_MANIFEST" ]] ||
                { echo "ERROR: set COCOSERVE_MLU_MODEL_MANIFEST to a readable model manifest" >&2; exit 2; }
        fi
    elif [[ "$MLU_RUNNER" == */* ]]; then
        [[ -x "$MLU_RUNNER" ]] ||
            { echo "ERROR: MLU runner is not executable: $MLU_RUNNER" >&2; exit 2; }
    else
        command -v "$MLU_RUNNER" >/dev/null ||
            { echo "ERROR: MLU runner is not on PATH: $MLU_RUNNER" >&2; exit 2; }
    fi

    shopt -s nullglob
    device_nodes=(/dev/cambricon_dev*)
    shopt -u nullglob
    if (( ${#device_nodes[@]} < DEVICE_COUNT )); then
        echo "ERROR: expected at least $DEVICE_COUNT Cambricon device nodes, found ${#device_nodes[@]}" >&2
        exit 2
    fi

    if command -v cnmon >/dev/null; then
        echo "[preflight] cnmon=$(command -v cnmon)"
        cnmon info || true
    else
        echo "[preflight] WARNING: cnmon not found; device nodes are present"
    fi
fi

echo "[preflight] PASS host=$(hostname) arch=$(uname -m) device=${DEVICE_TYPE}x${DEVICE_COUNT} backend=$BACKEND"
