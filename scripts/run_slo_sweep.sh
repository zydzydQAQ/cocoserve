#!/usr/bin/env bash
# scripts/run_slo_sweep.sh
#
# SLO sweep benchmark: for a fixed workload trace, run all four schedulers
# (Clockwork / Proteus / Shepherd / CocoServe) under each SLO value and
# each traffic pattern (Poisson=MAF-stable / MMPP=MAF-bursty).
#
# Results are used to reproduce Figure-22-style (line chart) and
# Figure-9-style (grouped bar chart) Goodput vs. SLO comparisons.
#
# Usage:
#   cd /path/to/cocoserve
#   ./scripts/run_slo_sweep.sh
#
# Override via environment variables:
#   SLOS          : space-separated SLO list in ms  (default shown below)
#   SEND_METHODS  : traffic send methods to run     (default "2 3")
#   SCHED_IDS     : scheduler ids to run            (default "1 2 3 4")
#   TRACE_FILE    : workload CSV (one integer per line = arrivals/sec)
#                   defaults to maf_peak30_16k.csv under each traffic dir
#   N_RUNS        : repetitions per config, results averaged (default 3)
#   BUILD         : build directory         (default ./build)
#   PORT          : TCP port                (default 19902)
#   SERVER_IP     : server address          (default 127.0.0.1)
#   PROFILER      : profiler CSV            (default config/profiler.csv)
#   IMAGE_PATH    : dummy image path        (default /dev/null)
#   SLEEP_START   : seconds to wait after starting server/worker (default 2)
#   OUT_DIR       : output directory
#                   (default outputs/slo_sweep_executed_latency)
#   SWEEP_FILE    : explicit output/resume CSV path

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

# ---- tunable parameters -------------------------------------------------------
BUILD="${BUILD:-./build}"
PORT="${PORT:-19902}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-2}"
N_RUNS="${N_RUNS:-3}"
OUT_DIR="${OUT_DIR:-outputs/slo_sweep_executed_latency}"

# SLO values to sweep (ms).  Covers tight → relaxed, includes 250 ms baseline S.
SLOS_ENV="${SLOS:-}"
if [[ -n "$SLOS_ENV" ]]; then
    read -r -a SLOS <<< "$SLOS_ENV"
else
    SLOS=( 50 100 150 250 500 750 1000 )
fi

SEND_METHODS_ENV="${SEND_METHODS:-2 3}"
read -r -a SEND_METHODS <<< "$SEND_METHODS_ENV"

SCHED_IDS_ENV="${SCHED_IDS:-1 2 3 4}"
read -r -a SCHED_IDS <<< "$SCHED_IDS_ENV"

# Fixed cluster: 2 worker groups (matches existing benchmark scripts)
WORKER_NUM=2
DEVICE_NAMES=("mlu100" "mlu270")
DEVICE_COUNTS=(3 2)

# Default workload traces (one per traffic mode)
POISSON_ROOT="${POISSON_ROOT:-inputs/generated_workloads/poisson}"
MMPP_ROOT="${MMPP_ROOT:-inputs/generated_workloads/mmpp}"
DEFAULT_TRACE_FILE="maf_peak30_16k.csv"

POISSON_CSV="${TRACE_FILE:-${POISSON_ROOT}/${DEFAULT_TRACE_FILE}}"
MMPP_CSV="${TRACE_FILE:-${MMPP_ROOT}/${DEFAULT_TRACE_FILE}}"

declare -A SCHED_NAME
SCHED_NAME[1]="Clockwork"
SCHED_NAME[2]="Proteus"
SCHED_NAME[3]="Shepherd"
SCHED_NAME[4]="CocoServe"

declare -A SEND_METHOD_NAME
SEND_METHOD_NAME[2]="Poisson"
SEND_METHOD_NAME[3]="MMPP"

# ---- sanity checks ------------------------------------------------------------
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_slo_sweep] ERROR: $BUILD/$BIN not found. Run 'cmake --build build' first." >&2
        exit 1
    fi
done

for f in "$POISSON_CSV" "$MMPP_CSV"; do
    if [[ ! -f "$f" ]]; then
        echo "[run_slo_sweep] ERROR: trace file not found: $f" >&2
        echo "  Run scripts/gen_maf_workloads.py first, or set TRACE_FILE/POISSON_ROOT/MMPP_ROOT." >&2
        exit 1
    fi
done

mkdir -p "$OUT_DIR"

# Number of replay seconds = number of lines in the trace CSV
TRACE_SECONDS_POISSON="$(awk 'NF {count++} END {print count+0}' "$POISSON_CSV")"
TRACE_SECONDS_MMPP="$(awk 'NF {count++} END {print count+0}' "$MMPP_CSV")"

# ---- locate or create sweep CSV (resume support) ------------------------------
HEADER="slo_ms,send_method,scheduler,total_tasks,success_count,executed_count,\
executed_slo_miss_count,rejected_count,missing_count,goodput_pct,\
slo_violation_pct,throughput_rps,latency_p50_ms,latency_p95_ms,latency_p99_ms,\
latency_avg_ms,success_latency_p50_ms,success_latency_p95_ms,\
success_latency_p99_ms,success_latency_avg_ms,avg_utilization_pct"

TOTAL_RUNS=$(( ${#SLOS[@]} * ${#SEND_METHODS[@]} * ${#SCHED_IDS[@]} ))

if [[ -n "${SWEEP_FILE:-}" ]]; then
    if [[ ! -f "$SWEEP_FILE" ]]; then
        mkdir -p "$(dirname "$SWEEP_FILE")"
        echo "$HEADER" > "$SWEEP_FILE"
        echo "[run_slo_sweep] Created new sweep file: $SWEEP_FILE"
    else
        echo "[run_slo_sweep] Resume mode: using $SWEEP_FILE"
    fi
else
    LATEST="$(ls -t "$OUT_DIR"/slo_sweep_executed_latency_*.csv 2>/dev/null | head -1 || true)"
    if [[ -n "$LATEST" ]]; then
        DONE="$(awk -F',' 'NR>1' "$LATEST" | wc -l)"
        if [[ "$DONE" -lt "$TOTAL_RUNS" ]]; then
            echo "[run_slo_sweep] Found incomplete sweep ($DONE/$TOTAL_RUNS rows): $LATEST"
            echo "[run_slo_sweep] Resuming. Delete that file to start fresh."
            SWEEP_FILE="$LATEST"
        fi
    fi
    if [[ -z "${SWEEP_FILE:-}" ]]; then
        TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
        SWEEP_FILE="${OUT_DIR}/slo_sweep_executed_latency_${TIMESTAMP}.csv"
        echo "$HEADER" > "$SWEEP_FILE"
        echo "[run_slo_sweep] Created new sweep file: $SWEEP_FILE"
    fi
fi

# ---- helpers ------------------------------------------------------------------
stop_processes() {
    local server_pid="$1"; shift
    kill "$server_pid" 2>/dev/null || true
    for pid in "$@"; do kill "$pid" 2>/dev/null || true; done
    sleep 1
    kill -9 "$server_pid" 2>/dev/null || true
    for pid in "$@"; do kill -9 "$pid" 2>/dev/null || true; done
    wait "$server_pid" 2>/dev/null || true
    for pid in "$@"; do wait "$pid" 2>/dev/null || true; done
}

kill_strays() {
    pkill -9 -x server_main 2>/dev/null || true
    pkill -9 -x worker_main 2>/dev/null || true
    pkill -9 -x client_main 2>/dev/null || true
    sleep 1
}

metrics_val() {
    awk -F',' -v key="$1" '$1==key{print $2}' "$CLIENT_METRICS_FILE" | tr -d '[:space:]'
}

metrics_val_or_zero() {
    local val
    val="$(metrics_val "$1")"
    if [[ -n "$val" ]]; then
        printf '%s' "$val"
    else
        printf '0'
    fi
}

already_done() {
    local slo="$1" mode="$2" sched="$3"
    awk -F',' -v s="$slo" -v m="$mode" -v n="$sched" \
        'NR>1 && $1==s && $2==m && $3==n {found=1; exit} END{exit !found}' \
        "$SWEEP_FILE" 2>/dev/null
}

# ---- print summary ------------------------------------------------------------
echo ""
echo "================================================================"
echo "  CocoServe SLO Sweep Benchmark"
echo "  Devices  : mlu100×3 + mlu270×2"
echo "  SLOs (ms): ${SLOS[*]}"
echo "  Modes    : ${SEND_METHODS[*]}  (2=Poisson, 3=MMPP)"
echo "  Schedulers: ${SCHED_IDS[*]}  (1=Clockwork, 2=Proteus, 3=Shepherd, 4=CocoServe)"
echo "  Repeats  : ${N_RUNS} run(s)/config"
echo "  Output   : $SWEEP_FILE"
echo "================================================================"

# ---- main loop ----------------------------------------------------------------
for SEND_M in "${SEND_METHODS[@]}"; do
    MODE_NAME="${SEND_METHOD_NAME[$SEND_M]}"

    if [[ "$SEND_M" -eq 2 ]]; then
        WORKLOAD_CSV="$POISSON_CSV"
        TRACE_SECONDS="$TRACE_SECONDS_POISSON"
    else
        WORKLOAD_CSV="$MMPP_CSV"
        TRACE_SECONDS="$TRACE_SECONDS_MMPP"
    fi

    echo ""
    echo "----------------------------------------------------------------"
    echo "  Mode: ${MODE_NAME}  trace=${WORKLOAD_CSV}  seconds=${TRACE_SECONDS}"
    echo "----------------------------------------------------------------"

    for SLO_MS in "${SLOS[@]}"; do

        # quick check: skip if all configured schedulers already recorded
        ALL_DONE=true
        for ID in "${SCHED_IDS[@]}"; do
            if ! already_done "$SLO_MS" "$MODE_NAME" "${SCHED_NAME[$ID]}"; then
                ALL_DONE=false; break
            fi
        done
        if $ALL_DONE; then
            echo "[run_slo_sweep] Skip mode=${MODE_NAME} SLO=${SLO_MS}ms (all done)"
            continue
        fi

        echo ""
        echo "  SLO=${SLO_MS}ms  mode=${MODE_NAME}"

        for ID in "${SCHED_IDS[@]}"; do
            NAME="${SCHED_NAME[$ID]}"

            if already_done "$SLO_MS" "$MODE_NAME" "$NAME"; then
                echo "  [skip] $NAME already recorded"
                continue
            fi

            echo ""
            echo "  Scheduler: $NAME (type=$ID)  SLO=${SLO_MS}ms  mode=${MODE_NAME}"

            acc_total=0; acc_success=0
            acc_executed=0; acc_executed_miss=0; acc_rejected=0; acc_missing=0
            acc_tput=0
            acc_p50=0;   acc_p95=0;    acc_p99=0
            acc_success_p50=0; acc_success_p95=0; acc_success_p99=0
            acc_avg_lat=0; acc_success_avg_lat=0; acc_util=0
            valid_runs=0

            for ((run=1; run<=N_RUNS; run++)); do
                echo "  [run ${run}/${N_RUNS}]"
                kill_strays

                "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
                SERVER_PID=$!
                sleep "$SLEEP_START"

                if ! kill -0 "$SERVER_PID" 2>/dev/null; then
                    echo "  [ERROR] server_main failed to start, skipping run" >&2
                    continue
                fi

                WORKER_PIDS=()
                for ((i=0; i<WORKER_NUM; i++)); do
                    "$BUILD/worker_main" "$SERVER_IP" "$PORT" \
                        "${DEVICE_NAMES[$i]}" "${DEVICE_COUNTS[$i]}" "$PROFILER" &
                    WORKER_PIDS+=($!)
                done
                sleep "$SLEEP_START"

                CLIENT_METRICS_FILE="/tmp/cocoserve_slo_client_$$.txt"
                set +e
                "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
                    "$SLO_MS" "$TRACE_SECONDS" "$SEND_M" "$WORKLOAD_CSV" \
                    2>&1 | tee "$CLIENT_METRICS_FILE"
                CLIENT_EXIT=${PIPESTATUS[0]}
                set -e

                if [[ $CLIENT_EXIT -ne 0 ]]; then
                    echo "  [WARNING] client_main exit code $CLIENT_EXIT" >&2
                fi

                if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
                    echo "  [WARNING] no metrics in run ${run}, skipping" >&2
                    stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
                    sleep 2
                    continue
                fi

                total_run="$(metrics_val_or_zero total_tasks)"
                success_run="$(metrics_val_or_zero success_count)"
                executed_run="$(metrics_val_or_zero executed_count)"
                executed_miss_run="$(metrics_val_or_zero executed_slo_miss_count)"
                rejected_run="$(metrics_val_or_zero rejected_count)"
                missing_run="$(metrics_val_or_zero missing_count)"

                acc_total=$(( acc_total + total_run ))
                acc_success=$(( acc_success + success_run ))
                acc_executed=$(( acc_executed + executed_run ))
                acc_executed_miss=$(( acc_executed_miss + executed_miss_run ))
                acc_rejected=$(( acc_rejected + rejected_run ))
                acc_missing=$(( acc_missing + missing_run ))
                acc_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    + $(metrics_val_or_zero effective_throughput)}")
                acc_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     + $(metrics_val_or_zero latency_p50_ms)}")
                acc_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     + $(metrics_val_or_zero latency_p95_ms)}")
                acc_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     + $(metrics_val_or_zero latency_p99_ms)}")
                acc_avg_lat=$(awk "BEGIN{printf \"%.3f\", $acc_avg_lat + $(metrics_val_or_zero latency_avg_ms)}")
                acc_success_p50=$(awk "BEGIN{printf \"%.3f\", $acc_success_p50 + $(metrics_val_or_zero success_latency_p50_ms)}")
                acc_success_p95=$(awk "BEGIN{printf \"%.3f\", $acc_success_p95 + $(metrics_val_or_zero success_latency_p95_ms)}")
                acc_success_p99=$(awk "BEGIN{printf \"%.3f\", $acc_success_p99 + $(metrics_val_or_zero success_latency_p99_ms)}")
                acc_success_avg_lat=$(awk "BEGIN{printf \"%.3f\", $acc_success_avg_lat + $(metrics_val_or_zero success_latency_avg_ms)}")
                run_util="$(awk -F',' '/^\[WORKERS_BEGIN\]/{f=1;next} /^\[WORKERS_END\]/{f=0} f && $1!="worker_id" && NF>=4 {s+=$4; n++} END{if(n>0) printf "%.1f",s/n; else print "0.0"}' "$CLIENT_METRICS_FILE")"
                acc_util=$(awk "BEGIN{printf \"%.1f\", $acc_util + $run_util}")
                valid_runs=$(( valid_runs + 1 ))

                stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
                sleep 2
            done

            # write averaged row
            if [[ $valid_runs -eq 0 ]]; then
                echo "  [ERROR] all ${N_RUNS} runs failed for $NAME" >&2
                echo "${SLO_MS},${MODE_NAME},${NAME},0,0,0,0,0,0,0,100,0,0,0,0,0,0,0,0,0,0" >> "$SWEEP_FILE"
                continue
            fi

            avg_total=$(awk "BEGIN{printf \"%.3f\", $acc_total / $valid_runs}")
            avg_success=$(awk "BEGIN{printf \"%.3f\", $acc_success / $valid_runs}")
            avg_executed=$(awk "BEGIN{printf \"%.3f\", $acc_executed / $valid_runs}")
            avg_rejected=$(awk "BEGIN{printf \"%.3f\", $acc_rejected / $valid_runs}")
            avg_executed_miss=$(awk "BEGIN{printf \"%.3f\", $avg_executed - $avg_success}")
            avg_missing=$(awk "BEGIN{printf \"%.3f\", $avg_total - $avg_executed - $avg_rejected}")
            goodput_pct=$(awk "BEGIN{if($avg_total>0) printf \"%.2f\", ($avg_success/$avg_total)*100; else printf \"0.00\"}")
            slo_vio_pct=$(awk "BEGIN{if($avg_total>0) printf \"%.2f\", 100-$goodput_pct; else printf \"100.00\"}")
            avg_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    / $valid_runs}")
            avg_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     / $valid_runs}")
            avg_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     / $valid_runs}")
            avg_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     / $valid_runs}")
            avg_lat=$(awk     "BEGIN{printf \"%.3f\", $acc_avg_lat / $valid_runs}")
            avg_success_p50=$(awk "BEGIN{printf \"%.3f\", $acc_success_p50 / $valid_runs}")
            avg_success_p95=$(awk "BEGIN{printf \"%.3f\", $acc_success_p95 / $valid_runs}")
            avg_success_p99=$(awk "BEGIN{printf \"%.3f\", $acc_success_p99 / $valid_runs}")
            avg_success_lat=$(awk "BEGIN{printf \"%.3f\", $acc_success_avg_lat / $valid_runs}")
            avg_util=$(awk    "BEGIN{printf \"%.1f\", $acc_util    / $valid_runs}")

            echo "${SLO_MS},${MODE_NAME},${NAME},${avg_total},${avg_success},\
${avg_executed},${avg_executed_miss},${avg_rejected},${avg_missing},\
${goodput_pct},${slo_vio_pct},${avg_tput},${avg_p50},${avg_p95},${avg_p99},\
${avg_lat},${avg_success_p50},${avg_success_p95},${avg_success_p99},\
${avg_success_lat},${avg_util}" >> "$SWEEP_FILE"

            echo "  -> [avg ${valid_runs}/${N_RUNS}] goodput=${goodput_pct}%  tput=${avg_tput}rps  p99=${avg_p99}ms  util=${avg_util}%"
        done
    done
done

echo ""
echo "================================================================"
echo "  SLO sweep complete!  Results: $SWEEP_FILE"
echo "  Rows: $(awk 'NR>1' "$SWEEP_FILE" | wc -l)"
echo "  Plot:"
echo "    python3 scripts/plot_slo_sweep.py $SWEEP_FILE"
echo "================================================================"
