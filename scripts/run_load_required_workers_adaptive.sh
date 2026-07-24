#!/usr/bin/env bash
# Adaptive load scalability experiment.
#
# For each (workload distribution, arrival rate, scheduler), start from W=1
# and increase workers until the scheduler reaches the SLO-goodput threshold.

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
RESUME="${RESUME:-0}"
BENCH_TIMEOUT_SEC="${BENCH_TIMEOUT_SEC:-900}"

TRACE_ROOT_POISSON="${TRACE_ROOT_POISSON:-inputs/generated_workloads/poisson}"
TRACE_ROOT_MMPP="${TRACE_ROOT_MMPP:-inputs/generated_workloads/mmpp}"

DIST_TYPES="${DIST_TYPES:-poisson mmpp}"
RATE_LABELS="${RATE_LABELS:-2k 4k 8k 16k 32k}"
SCHED_IDS="${SCHED_IDS:-1 2 3 4}"
THRESHOLD_PCT="${THRESHOLD_PCT:-95}"
MAX_WORKERS="${MAX_WORKERS:-400}"
WORKER_STEP="${WORKER_STEP:-2}"

OUT_DIR="${OUT_DIR:-outputs/${SLO_MS}/load_required_workers}"
mkdir -p "$OUT_DIR/logs" "$OUT_DIR/tmp"

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
RAW_CSV="${RAW_CSV:-${OUT_DIR}/load_required_workers_raw_${TIMESTAMP}.csv}"
REQUIRED_CSV="${REQUIRED_CSV:-${OUT_DIR}/load_required_workers_summary_${TIMESTAMP}.csv}"

for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[required_workers] ERROR: $BUILD/$BIN not found. Build first." >&2
        exit 1
    fi
done

RAW_HEADER="experiment_type,dist_type,rate_label,worker_count,run_idx,scheduler,trace_seconds,csv_total_tasks,total_tasks,success_count,slo_goodput,goodput_pct,executed_count,executed_slo_miss_count,rejected_count,missing_count,avg_utilization_pct,latency_p99_ms"
SUMMARY_HEADER="dist_type,rate_label,scheduler,required_workers,status,best_worker_count,best_goodput_pct,threshold_pct,max_workers"

if [[ "$RESUME" == "1" && -s "$RAW_CSV" ]]; then
    echo "[required_workers] RESUME=1; keeping existing raw CSV: $RAW_CSV"
else
    echo "$RAW_HEADER" > "$RAW_CSV"
fi

if [[ "$RESUME" == "1" && -s "$REQUIRED_CSV" ]]; then
    echo "[required_workers] RESUME=1; keeping existing summary CSV: $REQUIRED_CSV"
else
    echo "$SUMMARY_HEADER" > "$REQUIRED_CSV"
fi

declare -A SCHED_NAME
SCHED_NAME[1]="Clockwork"
SCHED_NAME[2]="Proteus"
SCHED_NAME[3]="Shepherd"
SCHED_NAME[4]="CocoServe"

declare -A SCHED_ID_BY_NAME
SCHED_ID_BY_NAME[Clockwork]=1
SCHED_ID_BY_NAME[Proteus]=2
SCHED_ID_BY_NAME[Shepherd]=3
SCHED_ID_BY_NAME[CocoServe]=4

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

append_comparison_rows() {
    local dist="$1"
    local rate="$2"
    local workers="$3"
    local run_idx="$4"
    local seconds="$5"
    local csv_total="$6"
    local cmp_csv="$7"
    awk -F',' -v OFS=',' \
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
            printf "load,%s,%s,%s,%s,%s,%s,%s,%s,%s,%.6f,%s,%s,%s,%s,%s,%s,%s\n",
                dist, rate, workers, run_idx, $1,
                seconds, csv_total, $2, $3, slo_goodput, $8,
                $4, $5, $6, $7, $17, $15
        }
    ' "$cmp_csv" >> "$RAW_CSV"
}

comparison_has_all_schedulers() {
    local cmp_csv="$1"
    local sched_ids="$2"
    local sched_id scheduler
    for sched_id in $sched_ids; do
        scheduler="${SCHED_NAME[$sched_id]:-}"
        if [[ -z "$scheduler" ]]; then
            return 1
        fi
        if ! awk -F',' -v s="$scheduler" 'NR > 1 && $1 == s {found=1} END {exit !found}' "$cmp_csv"; then
            return 1
        fi
    done
    return 0
}

summary_has_saturated() {
    local dist="$1"
    local rate="$2"
    local scheduler="$3"
    awk -F',' -v dist="$dist" -v rate="$rate" -v scheduler="$scheduler" '
        NR > 1 && $1 == dist && $2 == rate && $3 == scheduler && $5 == "saturated" {found=1}
        END {exit !found}
    ' "$REQUIRED_CSV"
}

raw_max_worker() {
    local dist="$1"
    local rate="$2"
    awk -F',' -v dist="$dist" -v rate="$rate" '
        NR > 1 && $1 == "load" && $2 == dist && $3 == rate {
            w = $4 + 0
            if (w > max_w) max_w = w
        }
        END {print max_w + 0}
    ' "$RAW_CSV"
}

raw_best_for_scheduler() {
    local dist="$1"
    local rate="$2"
    local scheduler="$3"
    awk -F',' -v dist="$dist" -v rate="$rate" -v scheduler="$scheduler" '
        NR > 1 && $1 == "load" && $2 == dist && $3 == rate && $6 == scheduler {
            pct = $12 + 0
            if (pct > best) {
                best = pct
                best_w = $4 + 0
            }
        }
        END {printf "%d %.2f\n", best_w + 0, best + 0}
    ' "$RAW_CSV"
}

run_one_w() {
    local dist="$1"
    local rate="$2"
    local W="$3"
    local sched_ids="$4"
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
        echo "[required_workers] ERROR: missing trace $csv_path" >&2
        return 1
    fi

    local seconds csv_total safe_sched cmp_csv log_file
    seconds="$(trace_seconds "$csv_path")"
    csv_total="$(trace_total_tasks "$csv_path")"
    safe_sched="$(echo "$sched_ids" | tr ' ' '_')"
    cmp_csv="${OUT_DIR}/tmp/load_${dist}_${rate}_W${W}_${safe_sched}_${TIMESTAMP}.csv"
    log_file="${OUT_DIR}/logs/load_${dist}_${rate}_W${W}_${safe_sched}_${TIMESTAMP}.log"

    set_worker_args "$W"
    echo "[required_workers] dist=${dist} rate=${rate} W=${W} sched_ids=${sched_ids} tasks=${csv_total}" >&2

    local bench_cmd=(
        env BUILD="$BUILD" PORT="$PORT" SERVER_IP="$SERVER_IP"
        PROFILER="$PROFILER" IMAGE_PATH="$IMAGE_PATH"
        WORKLOAD_CSV="$csv_path" SLEEP_START="$SLEEP_START"
        SCHED_IDS="$sched_ids" COMPARISON_OUT="$cmp_csv"
        bash "$SCRIPT_DIR/run_benchmark.sh"
        "$WORKER_NUM" "${WORKER_ARG_ARRAY[@]}"
        "$SLO_MS" "$seconds" "$send_method"
    )

    set +e
    if [[ "$BENCH_TIMEOUT_SEC" -gt 0 ]]; then
        timeout --kill-after=30s "$BENCH_TIMEOUT_SEC" "${bench_cmd[@]}" > "$log_file" 2>&1
    else
        "${bench_cmd[@]}" > "$log_file" 2>&1
    fi
    local exit_code=$?
    set -e

    if [[ ! -f "$cmp_csv" ]] || ! comparison_has_all_schedulers "$cmp_csv" "$sched_ids"; then
        echo "[required_workers] WARNING: failed run; log=$log_file" >&2
        return 1
    fi
    if [[ $exit_code -ne 0 ]]; then
        echo "[required_workers] WARNING: benchmark exited with code ${exit_code}, but comparison CSV is complete; accepting rows. log=$log_file" >&2
    fi
    append_comparison_rows "$dist" "$rate" "$W" 1 "$seconds" "$csv_total" "$cmp_csv"
    echo "$cmp_csv"
}

echo "================================================================"
echo "  Adaptive load scalability: required workers"
echo "  SLO=${SLO_MS}ms RUN_NUM=${RUN_NUM} threshold=${THRESHOLD_PCT}%"
echo "  Dists: ${DIST_TYPES}"
echo "  Rates: ${RATE_LABELS}"
echo "  Schedulers: ${SCHED_IDS}"
echo "  MAX_WORKERS=${MAX_WORKERS} WORKER_STEP=${WORKER_STEP}"
echo "  RESUME=${RESUME} BENCH_TIMEOUT_SEC=${BENCH_TIMEOUT_SEC}"
echo "  Raw CSV: ${RAW_CSV}"
echo "  Summary CSV: ${REQUIRED_CSV}"
echo "================================================================"

for dist in $DIST_TYPES; do
    for rate in $RATE_LABELS; do
        unsat_ids=""
        declare -A best_goodput=()
        declare -A best_worker=()

        for sched_id in $SCHED_IDS; do
            scheduler="${SCHED_NAME[$sched_id]:-Scheduler${sched_id}}"
            read -r best_w best_pct < <(raw_best_for_scheduler "$dist" "$rate" "$scheduler")
            best_goodput[$sched_id]="${best_pct:-0}"
            best_worker[$sched_id]="${best_w:-0}"
            if summary_has_saturated "$dist" "$rate" "$scheduler"; then
                echo "[required_workers] skip saturated ${dist}/${rate}/${scheduler}"
            else
                unsat_ids+="${sched_id} "
            fi
        done
        unsat_ids="$(echo "$unsat_ids" | xargs || true)"

        if [[ "$RESUME" == "1" ]]; then
            max_seen_w="$(raw_max_worker "$dist" "$rate")"
            if [[ "${max_seen_w:-0}" -gt 0 ]]; then
                W=$(( max_seen_w + WORKER_STEP ))
            else
                W=1
            fi
        else
            W=1
        fi
        while [[ -n "$unsat_ids" && "$W" -le "$MAX_WORKERS" ]]; do
            cmp_csv="$(run_one_w "$dist" "$rate" "$W" "$unsat_ids")" || true
            if [[ -z "${cmp_csv:-}" || ! -f "$cmp_csv" ]]; then
                W=$(( W + WORKER_STEP ))
                continue
            fi

            next_unsat=""
            while IFS=',' read -r scheduler total success executed exec_miss rejected missing goodput_pct rest; do
                [[ "$scheduler" == "scheduler" ]] && continue
                sched_id="${SCHED_ID_BY_NAME[$scheduler]:-}"
                [[ -z "$sched_id" ]] && continue
                if awk -v a="$goodput_pct" -v b="${best_goodput[$sched_id]}" 'BEGIN{exit !(a>b)}'; then
                    best_goodput[$sched_id]="$goodput_pct"
                    best_worker[$sched_id]="$W"
                fi
                if awk -v a="$goodput_pct" -v b="$THRESHOLD_PCT" 'BEGIN{exit !(a>=b)}'; then
                    echo "${dist},${rate},${scheduler},${W},saturated,${W},${goodput_pct},${THRESHOLD_PCT},${MAX_WORKERS}" >> "$REQUIRED_CSV"
                    echo "[required_workers] saturated ${dist}/${rate}/${scheduler} at W=${W} goodput=${goodput_pct}%"
                else
                    next_unsat+="${sched_id} "
                fi
            done < "$cmp_csv"

            unsat_ids="$(echo "$next_unsat" | xargs || true)"
            W=$(( W + WORKER_STEP ))
        done

        if [[ -n "$unsat_ids" ]]; then
            for sched_id in $unsat_ids; do
                scheduler="${SCHED_NAME[$sched_id]:-Scheduler${sched_id}}"
                echo "${dist},${rate},${scheduler},,censored,${best_worker[$sched_id]},${best_goodput[$sched_id]},${THRESHOLD_PCT},${MAX_WORKERS}" >> "$REQUIRED_CSV"
                echo "[required_workers] censored ${dist}/${rate}/${scheduler} best_W=${best_worker[$sched_id]} best_goodput=${best_goodput[$sched_id]}%"
            done
        fi
    done
done

echo "================================================================"
echo "  Done"
echo "  Raw CSV:     ${RAW_CSV}"
echo "  Summary CSV: ${REQUIRED_CSV}"
echo "================================================================"
