#!/usr/bin/env bash
# Validate generated trace CSVs by replaying them with method 2/3 and
# aggregating the benchmark output into a single CSV.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

BUILD="${BUILD:-./build}"
PORT="${PORT:-19901}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler_half.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-2}"
TRACE_ROOT="${TRACE_ROOT:-inputs/generated_workloads}"
CSV_GLOB_POISSON="${CSV_GLOB_POISSON:-poisson/maf_peak30_*.csv}"
CSV_GLOB_MMPP="${CSV_GLOB_MMPP:-mmpp/maf_peak30_*.csv}"
SLO_MS="${SLO_MS:-250}"
WORKER_ARGS="${WORKER_ARGS:-2 mlu100 3 mlu270 2}"

mkdir -p outputs

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
RESULT_CSV="${RESULT_CSV:-outputs/trace_csv_validation_${TIMESTAMP}.csv}"

for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_trace_csv_validation] ERROR: $BUILD/$BIN not found. Run 'cmake --build build' first." >&2
        exit 1
    fi
done

echo "dist_type,csv_path,rate_label,send_method,trace_seconds,csv_total_tasks,scheduler,client_total_tasks,success_count,executed_count,executed_slo_miss_count,rejected_count,missing_count,goodput_pct,throughput_rps,latency_p50_ms,latency_p95_ms,latency_p99_ms,latency_avg_ms,avg_utilization_pct,validation_status" > "$RESULT_CSV"

append_failure_rows() {
    local dist_type="$1"
    local csv_path="$2"
    local rate_label="$3"
    local send_method="$4"
    local trace_seconds="$5"
    local csv_total_tasks="$6"
    local status="$7"

    for scheduler in Clockwork Proteus Shepherd CocoServe; do
        echo "${dist_type},${csv_path},${rate_label},${send_method},${trace_seconds},${csv_total_tasks},${scheduler},0,0,0,0,0,0,0,0,0,0,0,0,0,${status}" >> "$RESULT_CSV"
    done
}

validate_one_csv() {
    local dist_type="$1"
    local csv_path="$2"
    local send_method="$3"

    local trace_seconds
    local csv_total_tasks
    local rate_label
    local benchmark_exit
    local log_file
    local tmp_cmp

    trace_seconds="$(awk 'NF {count++} END {print count+0}' "$csv_path")"
    csv_total_tasks="$(awk '{sum += $1} END {print sum+0}' "$csv_path")"
    rate_label="$(basename "$csv_path" .csv)"
    rate_label="${rate_label#maf_peak30_}"

    echo ""
    echo "========================================================"
    echo "  Validating: $csv_path"
    echo "  Dist      : $dist_type"
    echo "  Method    : $send_method"
    echo "  Seconds   : $trace_seconds"
    echo "  CSV total : $csv_total_tasks"
    echo "========================================================"

    tmp_cmp="$(mktemp /tmp/cocoserve_valid_XXXXXX.csv)"
    log_file="$(mktemp)"

    set +e
    env BUILD="$BUILD" PORT="$PORT" SERVER_IP="$SERVER_IP" \
        PROFILER="$PROFILER" IMAGE_PATH="$IMAGE_PATH" \
        WORKLOAD_CSV="$csv_path" SLEEP_START="$SLEEP_START" \
        COMPARISON_OUT="$tmp_cmp" \
        bash ./scripts/run_benchmark.sh $WORKER_ARGS "$SLO_MS" "$trace_seconds" "$send_method" \
        >"$log_file" 2>&1
    benchmark_exit=$?
    set -e

    if [[ $benchmark_exit -ne 0 || ! -s "$tmp_cmp" ]]; then
        echo "[run_trace_csv_validation] ERROR: benchmark failed for $csv_path" >&2
        append_failure_rows "$dist_type" "$csv_path" "$rate_label" "$send_method" "$trace_seconds" "$csv_total_tasks" "FAIL_CLIENT_EXIT"
        rm -f "$log_file" "$tmp_cmp"
        return
    fi

    while IFS=',' read -r scheduler client_total success_count executed_count executed_miss rejected_count missing_count goodput_pct slo_vio throughput_rps latency_p25 latency_p50 latency_p75 latency_p95 latency_p99 latency_avg avg_util; do
        [[ "$scheduler" == "scheduler" ]] && continue
        [[ -z "$scheduler" ]] && continue

        local status="PASS"
        if grep -q "no metrics detected for $scheduler" "$log_file"; then
            status="FAIL_NO_METRICS"
        elif [[ "${client_total:-0}" != "$csv_total_tasks" ]]; then
            status="FAIL_TASK_MISMATCH"
        elif grep -q "client_main exited with code" "$log_file" && [[ "${client_total:-0}" == "0" ]]; then
            status="FAIL_CLIENT_EXIT"
        fi

        echo "${dist_type},${csv_path},${rate_label},${send_method},${trace_seconds},${csv_total_tasks},${scheduler},${client_total:-0},${success_count:-0},${executed_count:-0},${executed_miss:-0},${rejected_count:-0},${missing_count:-0},${goodput_pct:-0},${throughput_rps:-0},${latency_p50:-0},${latency_p95:-0},${latency_p99:-0},${latency_avg:-0},${avg_util:-0},${status}" >> "$RESULT_CSV"
    done < "$tmp_cmp"

    rm -f "$log_file" "$tmp_cmp"
}

shopt -s nullglob
poisson_files=( "$TRACE_ROOT"/$CSV_GLOB_POISSON )
mmpp_files=( "$TRACE_ROOT"/$CSV_GLOB_MMPP )
shopt -u nullglob

if [[ ${#poisson_files[@]} -eq 0 && ${#mmpp_files[@]} -eq 0 ]]; then
    echo "[run_trace_csv_validation] ERROR: no matching CSV files found under $TRACE_ROOT" >&2
    exit 1
fi

for csv_path in "${poisson_files[@]}"; do
    validate_one_csv "poisson" "$csv_path" 2
done

for csv_path in "${mmpp_files[@]}"; do
    validate_one_csv "mmpp" "$csv_path" 3
done

echo ""
echo "[run_trace_csv_validation] Wrote summary to $RESULT_CSV"
