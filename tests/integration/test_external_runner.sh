#!/usr/bin/env bash
# End-to-end contract test for the external execution backend.

set -euo pipefail

BUILD="${1:?usage: test_external_runner.sh <build_dir>}"
ROOT="${2:?usage: test_external_runner.sh <build_dir> <source_dir>}"
PORT=19921
TMP_DIR="$(mktemp -d)"
SERVER_PID=""
WORKER_PID=""

cleanup() {
    if [[ -n "$WORKER_PID" ]]; then
        kill "$WORKER_PID" 2>/dev/null || true
        wait "$WORKER_PID" 2>/dev/null || true
    fi
    if [[ -n "$SERVER_PID" ]]; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

cd "$ROOT"

"$BUILD/server_main" "$PORT" 4 config/profiler.csv \
    >"$TMP_DIR/server.log" 2>&1 &
SERVER_PID=$!
sleep 0.25

"$BUILD/worker_main" 127.0.0.1 "$PORT" mlu100 1 \
    config/profiler.csv external /bin/true external-test \
    >"$TMP_DIR/worker.log" 2>&1 &
WORKER_PID=$!
sleep 0.25

"$BUILD/client_main" 127.0.0.1 "$PORT" /dev/null 1000 20 1 \
    >"$TMP_DIR/client.log" 2>&1

grep -q "Success count   : 20" "$TMP_DIR/client.log"
grep -q "backend=external" "$TMP_DIR/worker.log"

