#!/usr/bin/env bash
# Run CocoServe online-stage tick overhead on trace replay workloads.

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

TRACE_ROOT_POISSON="${TRACE_ROOT_POISSON:-inputs/generated_workloads/poisson}"
TRACE_ROOT_MMPP="${TRACE_ROOT_MMPP:-inputs/generated_workloads/mmpp}"
RATE_LABELS="${RATE_LABELS:-2k 8k 16k 32k}"
SCHED_IDS="${SCHED_IDS:-4 9}"

WORKER_NUM="${WORKER_NUM:-2}"
if [[ -n "${WORKER_ARGS:-}" ]]; then
    read -r -a WORKER_ARG_ARRAY <<< "$WORKER_ARGS"
else
    WORKER_ARG_ARRAY=(mlu100 3 mlu270 2)
fi

OUT_DIR="${OUT_DIR:-outputs/${SLO_MS}/overhead}"
mkdir -p "$OUT_DIR/logs" "$OUT_DIR/events"

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
RAW_CSV="${RAW_CSV:-${OUT_DIR}/online_overhead_raw_${TIMESTAMP}.csv}"
SUMMARY_CSV="${SUMMARY_CSV:-${OUT_DIR}/online_overhead_summary_${TIMESTAMP}.csv}"

for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[online_overhead] ERROR: $BUILD/$BIN not found. Build first." >&2
        exit 1
    fi
done

echo "dist_type,rate_label,run_idx,scheduler,event,seq,stage,wall_start_ms,wall_ms,cpu_ms,\
active_tick,active_model_count,worker_count,idle_worker_count,dispatch_count,\
dispatched_task_count,replan_triggered,planner_period_ms,status" > "$RAW_CSV"

declare -A SCHED_NAME
SCHED_NAME[4]="CocoServe"
SCHED_NAME[9]="CocoServeHerdILP"

trace_seconds() {
    awk 'NF {count++} END {print count+0}' "$1"
}

append_events() {
    local dist="$1"
    local rate="$2"
    local run_idx="$3"
    local scheduler="$4"
    local event_csv="$5"
    if [[ ! -f "$event_csv" ]]; then
        echo "[online_overhead] WARNING: missing overhead event CSV: $event_csv" >&2
        return
    fi
    awk -F',' -v OFS=',' -v dist="$dist" -v rate="$rate" -v run="$run_idx" \
        -v scheduler="$scheduler" \
        'NR==1 {next} NF>0 {print dist,rate,run,scheduler,$0}' "$event_csv" >> "$RAW_CSV"
}

run_one() {
    local dist="$1"
    local rate="$2"
    local run_idx="$3"
    local sched_id="$4"
    local scheduler="${SCHED_NAME[$sched_id]:-Scheduler${sched_id}}"

    local trace_root send_method
    if [[ "$dist" == "poisson" ]]; then
        trace_root="$TRACE_ROOT_POISSON"
        send_method=2
    else
        trace_root="$TRACE_ROOT_MMPP"
        send_method=3
    fi

    local csv_path="${trace_root}/maf_peak30_${rate}.csv"
    if [[ ! -f "$csv_path" ]]; then
        echo "[online_overhead] ERROR: missing trace $csv_path" >&2
        return 1
    fi

    local seconds
    seconds="$(trace_seconds "$csv_path")"
    local event_csv="${OUT_DIR}/events/${scheduler}_${dist}_${rate}_run${run_idx}_${TIMESTAMP}.csv"
    local cmp_csv="${OUT_DIR}/events/${scheduler}_${dist}_${rate}_run${run_idx}_${TIMESTAMP}_comparison.csv"
    local log_file="${OUT_DIR}/logs/online_${scheduler}_${dist}_${rate}_run${run_idx}_${TIMESTAMP}.log"

    echo "[online_overhead] scheduler=${scheduler} dist=${dist} rate=${rate} run=${run_idx}/${RUN_NUM}"
    set +e
    env BUILD="$BUILD" PORT="$PORT" SERVER_IP="$SERVER_IP" \
        PROFILER="$PROFILER" IMAGE_PATH="$IMAGE_PATH" \
        WORKLOAD_CSV="$csv_path" SLEEP_START="$SLEEP_START" \
        SCHED_IDS="$sched_id" COMPARISON_OUT="$cmp_csv" \
        COCOSERVE_OVERHEAD_ENABLE=1 \
        COCOSERVE_OVERHEAD_CSV="$event_csv" \
        bash "$SCRIPT_DIR/run_benchmark.sh" \
        "$WORKER_NUM" "${WORKER_ARG_ARRAY[@]}" \
        "$SLO_MS" "$seconds" "$send_method" \
        > "$log_file" 2>&1
    local exit_code=$?
    set -e

    if [[ $exit_code -ne 0 ]]; then
        echo "[online_overhead] WARNING: run failed; log=$log_file" >&2
        return 1
    fi

    append_events "$dist" "$rate" "$run_idx" "$scheduler" "$event_csv"
}

echo "================================================================"
echo "  CocoServe online overhead"
echo "  RUN_NUM=${RUN_NUM} SLO=${SLO_MS}ms"
echo "  Workers: ${WORKER_NUM} ${WORKER_ARG_ARRAY[*]}"
echo "  Rates: ${RATE_LABELS}"
echo "  Schedulers: ${SCHED_IDS}"
echo "  Raw CSV: ${RAW_CSV}"
echo "================================================================"

for dist in poisson mmpp; do
    for rate in $RATE_LABELS; do
        for run_idx in $(seq 1 "$RUN_NUM"); do
            for sched_id in $SCHED_IDS; do
                run_one "$dist" "$rate" "$run_idx" "$sched_id"
            done
        done
    done
done

python3 - "$RAW_CSV" "$SUMMARY_CSV" "$RUN_NUM" <<'PY'
import csv
import math
import sys
from collections import defaultdict

raw_path, summary_path, configured_runs = sys.argv[1], sys.argv[2], int(sys.argv[3])

def pct(values, percentile):
    if not values:
        return 0.0
    values = sorted(values)
    if len(values) == 1:
        return values[0]
    rank = (percentile / 100.0) * (len(values) - 1)
    lo = math.floor(rank)
    hi = math.ceil(rank)
    if lo == hi:
        return values[lo]
    return values[lo] + (values[hi] - values[lo]) * (rank - lo)

groups = defaultdict(list)
with open(raw_path, newline="") as f:
    reader = csv.DictReader(f)
    for row in reader:
        if row.get("event") != "tick":
            continue
        groups[(row["scheduler"], row["dist_type"], row["rate_label"])].append(row)

fields = [
    "scheduler", "dist_type", "rate_label", "runs",
    "all_tick_p50_us", "all_tick_p95_us", "all_tick_p99_us", "all_tick_max_us",
    "active_tick_p50_us", "active_tick_p95_us", "active_tick_p99_us", "active_tick_max_us",
    "mean_active_model_count", "mean_idle_worker_count", "mean_dispatch_count",
]

with open(summary_path, "w", newline="") as f:
    writer = csv.DictWriter(f, fieldnames=fields)
    writer.writeheader()
    for key in sorted(groups, key=lambda x: (x[0], x[1], x[2])):
        rows = groups[key]
        run_ids = {r["run_idx"] for r in rows}
        all_us = [float(r["wall_ms"]) * 1000.0 for r in rows]
        active = [r for r in rows if r.get("active_tick") == "1"]
        active_us = [float(r["wall_ms"]) * 1000.0 for r in active]
        active_den = active if active else rows
        writer.writerow({
            "scheduler": key[0],
            "dist_type": key[1],
            "rate_label": key[2],
            "runs": len(run_ids),
            "all_tick_p50_us": f"{pct(all_us, 50):.3f}",
            "all_tick_p95_us": f"{pct(all_us, 95):.3f}",
            "all_tick_p99_us": f"{pct(all_us, 99):.3f}",
            "all_tick_max_us": f"{max(all_us):.3f}" if all_us else "0.000",
            "active_tick_p50_us": f"{pct(active_us, 50):.3f}",
            "active_tick_p95_us": f"{pct(active_us, 95):.3f}",
            "active_tick_p99_us": f"{pct(active_us, 99):.3f}",
            "active_tick_max_us": f"{max(active_us):.3f}" if active_us else "0.000",
            "mean_active_model_count": f"{sum(float(r['active_model_count']) for r in active_den) / len(active_den):.3f}" if active_den else "0.000",
            "mean_idle_worker_count": f"{sum(float(r['idle_worker_count']) for r in active_den) / len(active_den):.3f}" if active_den else "0.000",
            "mean_dispatch_count": f"{sum(float(r['dispatch_count']) for r in active_den) / len(active_den):.3f}" if active_den else "0.000",
        })
        if len(run_ids) != configured_runs:
            print(f"[online_overhead] WARNING: {key} has {len(run_ids)} runs, expected {configured_runs}", file=sys.stderr)
PY

echo "================================================================"
echo "  Done"
echo "  Raw CSV:     ${RAW_CSV}"
echo "  Summary CSV: ${SUMMARY_CSV}"
echo "================================================================"
