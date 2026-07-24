#!/usr/bin/env bash
# Run CocoServe scalability experiments and report SLO goodput.
#
# SLO goodput is defined as success_count / trace_seconds, where
# success_count counts requests completed within the SLO.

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
RUN_NUM="${RUN_NUM:-1}"
SCHED_IDS="${SCHED_IDS:-1 2 3 4}"
RUN_LOAD="${RUN_LOAD:-1}"
RUN_RESOURCE="${RUN_RESOURCE:-1}"

TRACE_ROOT_POISSON="${TRACE_ROOT_POISSON:-inputs/generated_workloads/poisson}"
TRACE_ROOT_MMPP="${TRACE_ROOT_MMPP:-inputs/generated_workloads/mmpp}"

WORKER_COUNTS_LOAD="${WORKER_COUNTS_LOAD:-5 10 25 50}"
RATE_LABELS_LOAD="${RATE_LABELS_LOAD:-2k 4k 8k 16k 32k}"
DIST_TYPES_LOAD="${DIST_TYPES_LOAD:-poisson mmpp}"
WORKER_COUNTS_RESOURCE="${WORKER_COUNTS_RESOURCE:-5 10 25 50 100 200 400}"
RESOURCE_RATE="${RESOURCE_RATE:-128k}"

OUT_DIR="${OUT_DIR:-outputs/${SLO_MS}/scalability}"
mkdir -p "$OUT_DIR/logs" "$OUT_DIR/tmp"

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
RAW_CSV="${RAW_CSV:-${OUT_DIR}/scalability_slo_goodput_raw_${TIMESTAMP}.csv}"
SUMMARY_CSV="${SUMMARY_CSV:-${OUT_DIR}/scalability_slo_goodput_summary_${TIMESTAMP}.csv}"

for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[scalability] ERROR: $BUILD/$BIN not found. Build first." >&2
        exit 1
    fi
done

echo "experiment_type,dist_type,rate_label,worker_count,run_idx,scheduler,trace_seconds,csv_total_tasks,total_tasks,success_count,slo_goodput,goodput_pct,executed_count,executed_slo_miss_count,rejected_count,missing_count,avg_utilization_pct,latency_p99_ms" > "$RAW_CSV"

declare -A SCHED_NAME
SCHED_NAME[1]="Clockwork"
SCHED_NAME[2]="Proteus"
SCHED_NAME[3]="Shepherd"
SCHED_NAME[4]="CocoServe"

set_worker_args() {
    local W="$1"
    local mlu100=$(( W * 3 / 5 ))
    local mlu270=$(( W - mlu100 ))
    if [[ "$mlu100" -le 0 ]]; then
        mlu100=1
        mlu270=$(( W - 1 ))
    fi
    if [[ "$mlu270" -le 0 ]]; then
        WORKER_NUM=1
        WORKER_ARG_ARRAY=(mlu100 "$mlu100")
    else
        WORKER_NUM=2
        WORKER_ARG_ARRAY=(mlu100 "$mlu100" mlu270 "$mlu270")
    fi
}

trace_seconds() {
    awk 'NF {count++} END {print count+0}' "$1"
}

trace_total_tasks() {
    awk '{sum += $1} END {print sum+0}' "$1"
}

append_failure_rows() {
    local experiment="$1"
    local dist="$2"
    local rate="$3"
    local workers="$4"
    local run_idx="$5"
    local seconds="$6"
    local csv_total="$7"
    for sched_id in $SCHED_IDS; do
        local scheduler="${SCHED_NAME[$sched_id]:-Scheduler${sched_id}}"
        echo "${experiment},${dist},${rate},${workers},${run_idx},${scheduler},${seconds},${csv_total},0,0,0,0,0,0,0,0,0,0" >> "$RAW_CSV"
    done
}

append_comparison_rows() {
    local experiment="$1"
    local dist="$2"
    local rate="$3"
    local workers="$4"
    local run_idx="$5"
    local seconds="$6"
    local csv_total="$7"
    local cmp_csv="$8"
    awk -F',' -v OFS=',' \
        -v experiment="$experiment" \
        -v dist="$dist" \
        -v rate="$rate" \
        -v workers="$workers" \
        -v run_idx="$run_idx" \
        -v seconds="$seconds" \
        -v csv_total="$csv_total" '
        NR == 1 { next }
        NF > 0 {
            success = $3 + 0
            slo_goodput = (seconds > 0) ? success / seconds : 0
            printf "%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%.6f,%s,%s,%s,%s,%s,%s,%s\n",
                experiment, dist, rate, workers, run_idx, $1,
                seconds, csv_total, $2, $3, slo_goodput, $8,
                $4, $5, $6, $7, $17, $15
        }
    ' "$cmp_csv" >> "$RAW_CSV"
}

run_one() {
    local experiment="$1"
    local dist="$2"
    local rate="$3"
    local workers="$4"
    local run_idx="$5"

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
        echo "[scalability] ERROR: missing trace $csv_path" >&2
        return 1
    fi

    local seconds csv_total
    seconds="$(trace_seconds "$csv_path")"
    csv_total="$(trace_total_tasks "$csv_path")"
    set_worker_args "$workers"

    local safe_sched
    safe_sched="$(echo "$SCHED_IDS" | tr ' ' '_')"
    local cmp_csv="${OUT_DIR}/tmp/${experiment}_${dist}_${rate}_W${workers}_run${run_idx}_${safe_sched}_${TIMESTAMP}.csv"
    local log_file="${OUT_DIR}/logs/${experiment}_${dist}_${rate}_W${workers}_run${run_idx}_${TIMESTAMP}.log"

    echo "[scalability] experiment=${experiment} dist=${dist} rate=${rate} W=${workers} run=${run_idx}/${RUN_NUM} tasks=${csv_total}"

    set +e
    env BUILD="$BUILD" PORT="$PORT" SERVER_IP="$SERVER_IP" \
        PROFILER="$PROFILER" IMAGE_PATH="$IMAGE_PATH" \
        WORKLOAD_CSV="$csv_path" SLEEP_START="$SLEEP_START" \
        SCHED_IDS="$SCHED_IDS" COMPARISON_OUT="$cmp_csv" \
        bash "$SCRIPT_DIR/run_benchmark.sh" \
        "$WORKER_NUM" "${WORKER_ARG_ARRAY[@]}" \
        "$SLO_MS" "$seconds" "$send_method" \
        > "$log_file" 2>&1
    local exit_code=$?
    set -e

    if [[ $exit_code -ne 0 || ! -f "$cmp_csv" ]]; then
        echo "[scalability] WARNING: run failed; log=$log_file" >&2
        append_failure_rows "$experiment" "$dist" "$rate" "$workers" "$run_idx" "$seconds" "$csv_total"
        return 0
    fi

    append_comparison_rows "$experiment" "$dist" "$rate" "$workers" "$run_idx" "$seconds" "$csv_total" "$cmp_csv"
}

echo "================================================================"
echo "  SLO goodput scalability"
echo "  SLO=${SLO_MS}ms RUN_NUM=${RUN_NUM}"
echo "  Schedulers: ${SCHED_IDS}"
echo "  Run load: ${RUN_LOAD}"
echo "  Run resource: ${RUN_RESOURCE}"
echo "  Load workers: ${WORKER_COUNTS_LOAD}"
echo "  Load rates: ${RATE_LABELS_LOAD}"
echo "  Load dists: ${DIST_TYPES_LOAD}"
echo "  Resource workers: ${WORKER_COUNTS_RESOURCE}"
echo "  Resource rate: ${RESOURCE_RATE}"
echo "  Raw CSV: ${RAW_CSV}"
echo "================================================================"

if [[ "$RUN_LOAD" != "0" ]]; then
    for W in $WORKER_COUNTS_LOAD; do
        for dist in $DIST_TYPES_LOAD; do
            for rate in $RATE_LABELS_LOAD; do
                for run_idx in $(seq 1 "$RUN_NUM"); do
                    run_one "load" "$dist" "$rate" "$W" "$run_idx"
                done
            done
        done
    done
fi

if [[ "$RUN_RESOURCE" != "0" ]]; then
    for W in $WORKER_COUNTS_RESOURCE; do
        for dist in poisson mmpp; do
            for run_idx in $(seq 1 "$RUN_NUM"); do
                run_one "resource" "$dist" "$RESOURCE_RATE" "$W" "$run_idx"
            done
        done
    done
fi

python3 - "$RAW_CSV" "$SUMMARY_CSV" <<'PY'
import csv
import sys
from collections import defaultdict

raw_path, summary_path = sys.argv[1], sys.argv[2]

numeric_fields = [
    "trace_seconds",
    "csv_total_tasks",
    "total_tasks",
    "success_count",
    "slo_goodput",
    "goodput_pct",
    "executed_count",
    "executed_slo_miss_count",
    "rejected_count",
    "missing_count",
    "avg_utilization_pct",
    "latency_p99_ms",
]
key_fields = ["experiment_type", "dist_type", "rate_label", "worker_count", "scheduler"]

groups = defaultdict(list)
with open(raw_path, newline="") as f:
    reader = csv.DictReader(f)
    for row in reader:
        groups[tuple(row[k] for k in key_fields)].append(row)

fields = [
    "experiment_type", "dist_type", "rate_label", "worker_count", "scheduler",
    "runs", "runs_ok",
    "trace_seconds", "csv_total_tasks", "total_tasks", "success_count",
    "slo_goodput", "goodput_pct", "executed_count", "executed_slo_miss_count",
    "rejected_count", "missing_count", "avg_utilization_pct", "latency_p99_ms",
]

def mean(rows, field):
    vals = []
    for row in rows:
        try:
            vals.append(float(row.get(field, 0) or 0))
        except ValueError:
            vals.append(0.0)
    return sum(vals) / len(vals) if vals else 0.0

def sort_key(item):
    exp, dist, rate, workers, scheduler = item[0]
    exp_order = {"load": 0, "resource": 1}.get(exp, 99)
    dist_order = {"poisson": 0, "mmpp": 1}.get(dist, 99)
    try:
        rate_num = int(rate[:-1]) if rate.endswith("k") else int(rate)
    except ValueError:
        rate_num = 0
    return (exp_order, dist_order, int(workers), rate_num, scheduler)

with open(summary_path, "w", newline="") as f:
    writer = csv.DictWriter(f, fieldnames=fields)
    writer.writeheader()
    for key, rows in sorted(groups.items(), key=sort_key):
        out = {field: key[i] for i, field in enumerate(key_fields)}
        out["runs"] = len(rows)
        out["runs_ok"] = sum(1 for row in rows if float(row.get("total_tasks", 0) or 0) > 0)
        trace_seconds = mean(rows, "trace_seconds")
        success_count = mean(rows, "success_count")
        for field in numeric_fields:
            out[field] = mean(rows, field)
        out["trace_seconds"] = trace_seconds
        out["success_count"] = success_count
        out["slo_goodput"] = success_count / trace_seconds if trace_seconds > 0 else 0.0
        for field in numeric_fields:
            if field in {"trace_seconds", "csv_total_tasks", "total_tasks", "success_count",
                         "executed_count", "executed_slo_miss_count", "rejected_count", "missing_count"}:
                out[field] = f"{out[field]:.3f}"
            else:
                out[field] = f"{out[field]:.6f}"
        writer.writerow(out)

print(f"[scalability] summary rows: {len(groups)}")
PY

echo "================================================================"
echo "  Done"
echo "  Raw CSV:     ${RAW_CSV}"
echo "  Summary CSV: ${SUMMARY_CSV}"
echo "================================================================"
