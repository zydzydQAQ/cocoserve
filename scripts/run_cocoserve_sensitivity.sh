#!/usr/bin/env bash
# CocoServe parameter sensitivity benchmark.
#
# Default experiment:
#   3x mlu100 + 2x mlu270, SLO=250ms, RUN_NUM=5
#   Poisson/MMPP 2k,4k,8k,16k request/s traces
#   one-factor sweeps:
#     planner period:    50 100 200 500 1000 2000 ms
#     smoothing window:  50 100 200 500 1000 ms
#     urgency alpha:     0 1 3 6 9
#
# Example:
#   RUN_NUM=5 ./scripts/run_cocoserve_sensitivity.sh
#
# Useful smoke override:
#   RUN_NUM=1 SWEEPS=planner RATE_LABELS=2k PLANNER_VALUES=200 \
#     ./scripts/run_cocoserve_sensitivity.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

BUILD="${BUILD:-./build}"
PORT="${PORT:-19901}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-2}"

SLO_MS="${SLO_MS:-250}"
RUN_NUM="${RUN_NUM:-5}"
WORKER_NUM="${WORKER_NUM:-2}"
if [[ -n "${WORKER_ARGS:-}" ]]; then
    read -r -a WORKER_ARG_ARRAY <<< "$WORKER_ARGS"
else
    WORKER_ARG_ARRAY=(mlu100 3 mlu270 2)
fi

DEFAULT_PLANNER_PERIOD_MS="${DEFAULT_PLANNER_PERIOD_MS:-200}"
DEFAULT_SMOOTHING_WINDOW_MS="${DEFAULT_SMOOTHING_WINDOW_MS:-100}"
DEFAULT_URGENCY_ALPHA="${DEFAULT_URGENCY_ALPHA:-3}"

read -r -a RATE_LABEL_ARRAY <<< "${RATE_LABELS:-2k 4k 8k 16k}"
read -r -a PLANNER_VALUE_ARRAY <<< "${PLANNER_VALUES:-50 100 200 500 1000 2000}"
read -r -a SMOOTHING_VALUE_ARRAY <<< "${SMOOTHING_VALUES:-50 100 200 500 1000}"
read -r -a URGENCY_VALUE_ARRAY <<< "${URGENCY_VALUES:-0 1 3 6 9}"
read -r -a SWEEP_ARRAY <<< "${SWEEPS:-planner smoothing urgency}"

TRACE_ROOT_POISSON="${TRACE_ROOT_POISSON:-inputs/generated_workloads/poisson}"
TRACE_ROOT_MMPP="${TRACE_ROOT_MMPP:-inputs/generated_workloads/mmpp}"

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
OUT_DIR="${OUT_DIR:-outputs/${SLO_MS}/sensitivity}"
mkdir -p "$OUT_DIR/logs"

RAW_CSV="${RAW_CSV:-${OUT_DIR}/cocoserve_sensitivity_${TIMESTAMP}.csv}"
SUMMARY_CSV="${SUMMARY_CSV:-${OUT_DIR}/cocoserve_sensitivity_${TIMESTAMP}_summary.csv}"

echo "sweep,param_value,dist_type,rate_label,csv_path,run_idx,\
planner_period_ms,smoothing_window_ms,urgency_alpha,total_tasks,\
success_count,executed_count,executed_slo_miss_count,rejected_count,\
missing_count,goodput_pct,slo_violation_pct,throughput_rps,latency_p25_ms,\
latency_p50_ms,latency_p75_ms,latency_p95_ms,latency_p99_ms,\
latency_avg_ms,avg_utilization_pct,run_status,log_file" > "$RAW_CSV"

append_failure_row() {
    local sweep="$1"
    local value="$2"
    local dist="$3"
    local rate="$4"
    local csv_path="$5"
    local run_idx="$6"
    local planner="$7"
    local smoothing="$8"
    local urgency="$9"
    local status="${10}"
    local log_file="${11}"

    echo "${sweep},${value},${dist},${rate},${csv_path},${run_idx},\
${planner},${smoothing},${urgency},0,0,0,0,0,0,0,100,0,0,0,0,0,0,0,0,\
${status},${log_file}" >> "$RAW_CSV"
}

append_success_row() {
    local sweep="$1"
    local value="$2"
    local dist="$3"
    local rate="$4"
    local csv_path="$5"
    local run_idx="$6"
    local planner="$7"
    local smoothing="$8"
    local urgency="$9"
    local log_file="${10}"
    local row="${11}"

    local scheduler total success executed exec_miss rejected missing
    local goodput slo_vio tput p25 p50 p75 p95 p99 avg_lat util
    IFS=',' read -r scheduler total success executed exec_miss rejected missing \
        goodput slo_vio tput p25 p50 p75 p95 p99 avg_lat util <<< "$row"

    echo "${sweep},${value},${dist},${rate},${csv_path},${run_idx},\
${planner},${smoothing},${urgency},${total:-0},${success:-0},\
${executed:-0},${exec_miss:-0},${rejected:-0},${missing:-0},\
${goodput:-0},${slo_vio:-100},${tput:-0},${p25:-0},${p50:-0},${p75:-0},\
${p95:-0},${p99:-0},${avg_lat:-0},${util:-0},ok,${log_file}" >> "$RAW_CSV"
}

trace_info() {
    local csv_path="$1"
    awk 'NF {seconds++; total += $1} END {printf "%d,%d", seconds+0, total+0}' "$csv_path"
}

run_one() {
    local sweep="$1"
    local value="$2"
    local dist="$3"
    local rate="$4"
    local run_idx="$5"
    local planner="$6"
    local smoothing="$7"
    local urgency="$8"

    local trace_root send_method
    if [[ "$dist" == "poisson" ]]; then
        trace_root="$TRACE_ROOT_POISSON"
        send_method=2
    else
        trace_root="$TRACE_ROOT_MMPP"
        send_method=3
    fi

    local csv_path="${trace_root}/maf_peak30_${rate}.csv"
    local log_file="${OUT_DIR}/logs/${sweep}_${value}_${dist}_${rate}_run${run_idx}.log"
    local tmp_cmp="/tmp/cocoserve_sensitivity_${sweep}_${value}_${dist}_${rate}_${run_idx}_$$.csv"

    if [[ ! -f "$csv_path" ]]; then
        echo "[sensitivity] missing trace: $csv_path" >&2
        append_failure_row "$sweep" "$value" "$dist" "$rate" "$csv_path" \
            "$run_idx" "$planner" "$smoothing" "$urgency" "missing_trace" "$log_file"
        return
    fi

    local info trace_seconds csv_total_tasks
    info="$(trace_info "$csv_path")"
    trace_seconds="${info%,*}"
    csv_total_tasks="${info#*,}"

    echo "[sensitivity] sweep=${sweep} value=${value} dist=${dist} rate=${rate} run=${run_idx}/${RUN_NUM} tasks=${csv_total_tasks}"

    set +e
    env BUILD="$BUILD" PORT="$PORT" SERVER_IP="$SERVER_IP" \
        PROFILER="$PROFILER" IMAGE_PATH="$IMAGE_PATH" \
        WORKLOAD_CSV="$csv_path" SLEEP_START="$SLEEP_START" \
        SCHED_IDS=4 COMPARISON_OUT="$tmp_cmp" \
        COCOSERVE_PLAN_PERIOD_MS="$planner" \
        COCOSERVE_SMOOTHING_WINDOW_MS="$smoothing" \
        COCOSERVE_URGENCY_ALPHA="$urgency" \
        bash "$SCRIPT_DIR/run_benchmark.sh" \
        "$WORKER_NUM" "${WORKER_ARG_ARRAY[@]}" \
        "$SLO_MS" "$trace_seconds" "$send_method" \
        > "$log_file" 2>&1
    local exit_code=$?
    set -e

    if [[ $exit_code -ne 0 || ! -f "$tmp_cmp" ]]; then
        echo "[sensitivity] run failed; log=$log_file" >&2
        append_failure_row "$sweep" "$value" "$dist" "$rate" "$csv_path" \
            "$run_idx" "$planner" "$smoothing" "$urgency" "failed" "$log_file"
        rm -f "$tmp_cmp"
        return
    fi

    local row
    row="$(awk -F',' 'NR>1 && $1=="CocoServe"{print; exit}' "$tmp_cmp")"
    rm -f "$tmp_cmp"

    if [[ -z "$row" ]]; then
        echo "[sensitivity] CocoServe metrics missing; log=$log_file" >&2
        append_failure_row "$sweep" "$value" "$dist" "$rate" "$csv_path" \
            "$run_idx" "$planner" "$smoothing" "$urgency" "missing_metrics" "$log_file"
        return
    fi

    append_success_row "$sweep" "$value" "$dist" "$rate" "$csv_path" \
        "$run_idx" "$planner" "$smoothing" "$urgency" "$log_file" "$row"
}

run_sweep() {
    local sweep="$1"
    shift

    local value dist rate run_idx
    for value in "$@"; do
        local planner="$DEFAULT_PLANNER_PERIOD_MS"
        local smoothing="$DEFAULT_SMOOTHING_WINDOW_MS"
        local urgency="$DEFAULT_URGENCY_ALPHA"

        case "$sweep" in
            planner|planner_period|planner_period_ms)
                planner="$value"
                sweep="planner_period_ms"
                ;;
            smoothing|smoothing_window|smoothing_window_ms)
                smoothing="$value"
                sweep="smoothing_window_ms"
                ;;
            urgency|urgency_alpha)
                urgency="$value"
                sweep="urgency_alpha"
                ;;
            *)
                echo "[sensitivity] unknown sweep: $sweep" >&2
                return 1
                ;;
        esac

        for dist in poisson mmpp; do
            for rate in "${RATE_LABEL_ARRAY[@]}"; do
                for run_idx in $(seq 1 "$RUN_NUM"); do
                    run_one "$sweep" "$value" "$dist" "$rate" "$run_idx" \
                        "$planner" "$smoothing" "$urgency"
                done
            done
        done
    done
}

echo "================================================================"
echo "  CocoServe sensitivity benchmark"
echo "  SLO=${SLO_MS}ms RUN_NUM=${RUN_NUM}"
echo "  Workers: ${WORKER_NUM} ${WORKER_ARG_ARRAY[*]}"
echo "  Rates: ${RATE_LABEL_ARRAY[*]}"
echo "  Sweeps: ${SWEEP_ARRAY[*]}"
echo "  Raw CSV: ${RAW_CSV}"
echo "================================================================"

for sweep in "${SWEEP_ARRAY[@]}"; do
    case "$sweep" in
        planner|planner_period|planner_period_ms)
            run_sweep "$sweep" "${PLANNER_VALUE_ARRAY[@]}"
            ;;
        smoothing|smoothing_window|smoothing_window_ms)
            run_sweep "$sweep" "${SMOOTHING_VALUE_ARRAY[@]}"
            ;;
        urgency|urgency_alpha)
            run_sweep "$sweep" "${URGENCY_VALUE_ARRAY[@]}"
            ;;
        *)
            echo "[sensitivity] unknown sweep in SWEEPS: $sweep" >&2
            exit 1
            ;;
    esac
done

python3 - "$RAW_CSV" "$SUMMARY_CSV" <<'PY'
import csv
import statistics
import sys
from collections import defaultdict

raw_path, summary_path = sys.argv[1], sys.argv[2]
key_fields = [
    "sweep", "param_value", "dist_type", "rate_label",
    "planner_period_ms", "smoothing_window_ms", "urgency_alpha",
]
numeric_fields = [
    "total_tasks", "success_count", "executed_count",
    "executed_slo_miss_count", "rejected_count", "missing_count",
    "goodput_pct", "slo_violation_pct", "throughput_rps",
    "latency_p25_ms", "latency_p50_ms", "latency_p75_ms",
    "latency_p95_ms", "latency_p99_ms", "latency_avg_ms",
    "avg_utilization_pct",
]

groups = defaultdict(list)
with open(raw_path, newline="") as f:
    reader = csv.DictReader(f)
    for row in reader:
        key = tuple(row[k] for k in key_fields)
        if row.get("run_status") == "ok":
            groups[key].append(row)

summary_fields = key_fields + ["runs_ok"]
for field in numeric_fields:
    summary_fields.append(f"{field}_mean")
summary_fields.append("goodput_pct_std")

with open(summary_path, "w", newline="") as f:
    writer = csv.DictWriter(f, fieldnames=summary_fields)
    writer.writeheader()
    for key in sorted(groups):
        rows = groups[key]
        out = {field: key[i] for i, field in enumerate(key_fields)}
        out["runs_ok"] = len(rows)
        for field in numeric_fields:
            vals = [float(r[field]) for r in rows if r.get(field, "") != ""]
            out[f"{field}_mean"] = f"{(sum(vals) / len(vals)):.3f}" if vals else "0.000"
        goodput_vals = [float(r["goodput_pct"]) for r in rows]
        out["goodput_pct_std"] = (
            f"{statistics.pstdev(goodput_vals):.3f}"
            if len(goodput_vals) > 1 else "0.000"
        )
        writer.writerow(out)
PY

echo "================================================================"
echo "  Done"
echo "  Raw CSV:     $RAW_CSV"
echo "  Summary CSV: $SUMMARY_CSV"
echo "================================================================"
