#!/usr/bin/env bash
# scripts/run_sweep.sh
#
# 多参数横扫基准测试：对四种调度器（Clockwork/Proteus/Shepherd/CocoServe）
# 在多组 (SLO × 任务数) 参数下依次运行，将结果追加到单个聚合 CSV 文件中。
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/run_sweep.sh
#
# 可通过环境变量覆盖：
#   SWEEP_FILE   : 已有的 sweep CSV 路径（断点续跑时指定）
#   BUILD        : 构建目录（默认 ./build）
#   PORT         : 端口号（默认 19900）
#   SERVER_IP    : 服务器 IP（默认 127.0.0.1）
#   PROFILER     : profiler CSV 路径（默认 config/profiler_half.csv）
#   IMAGE_PATH   : 图片路径（默认 /dev/null）
#   WORKLOAD_CSV : 负载 CSV（默认 inputs/workload_sample.csv）
#   SLEEP_START  : server/worker 启动等待秒数（默认 2）
#   N_RUNS       : 每个配置重复运行次数，结果取平均（默认 3，设为 1 可快速验证）

set -euo pipefail

# ---- 切换到项目根目录 ----
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

# ---- 可选环境变量 ----
BUILD="${BUILD:-./build}"
PORT="${PORT:-19900}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
WORKLOAD_CSV="${WORKLOAD_CSV:-inputs/workload_sample.csv}"
SLEEP_START="${SLEEP_START:-2}"
N_RUNS="${N_RUNS:-3}"      # 每个配置重复运行次数，取平均（N_RUNS=1 可快速验证）

# ---- 固定参数 ----
DEVICE_NAMES=("mlu100" "mlu270")
DEVICE_COUNTS=(3 2)
WORKER_NUM=2
SEND_METHOD=1

# SLOS=(50 100 200 300 400 500)
SLOS=(250)
TASKS=(2000 4000 8000 16000 32000)

declare -A SCHED_NAME
SCHED_NAME[1]="Clockwork"
SCHED_NAME[2]="Proteus"
SCHED_NAME[3]="Shepherd"
SCHED_NAME[4]="CocoServe"

# ---- 检查二进制 ----
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_sweep] ERROR: $BUILD/$BIN not found. Run 'cmake --build build' first." >&2
        exit 1
    fi
done

mkdir -p outputs

# ---- 定位或新建 sweep CSV（断点续跑支持） ----
HEADER="slo_ms,task_num,scheduler,total_tasks,success_count,goodput_pct,\
slo_violation_pct,throughput_rps,latency_p50_ms,latency_p95_ms,latency_p99_ms,\
latency_avg_ms,avg_utilization_pct"

if [[ -n "${SWEEP_FILE:-}" ]]; then
    if [[ ! -f "$SWEEP_FILE" ]]; then
        echo "[run_sweep] ERROR: SWEEP_FILE '$SWEEP_FILE' not found." >&2
        exit 1
    fi
    echo "[run_sweep] 续跑模式：使用已有 sweep 文件 $SWEEP_FILE"
else
    # 尝试找最近一次未完成的 sweep 文件
    LATEST="$(ls -t outputs/sweep_*.csv 2>/dev/null | head -1 || true)"
    TOTAL_RUNS=$(( ${#SLOS[@]} * ${#TASKS[@]} * 4 ))
    if [[ -n "$LATEST" ]]; then
        DONE="$(awk -F',' 'NR>1' "$LATEST" | wc -l)"
        if [[ "$DONE" -lt "$TOTAL_RUNS" ]]; then
            echo "[run_sweep] 发现未完成的 sweep 文件（已完成 $DONE/$TOTAL_RUNS 行）：$LATEST"
            echo "[run_sweep] 自动续跑。如需全新运行，请删除该文件后重试。"
            SWEEP_FILE="$LATEST"
        fi
    fi
    if [[ -z "${SWEEP_FILE:-}" ]]; then
        TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
        SWEEP_FILE="outputs/sweep_${TIMESTAMP}.csv"
        echo "$HEADER" > "$SWEEP_FILE"
        echo "[run_sweep] 新建 sweep 文件：$SWEEP_FILE"
    fi
fi

# ---- 辅助函数 ----
stop_processes() {
    local server_pid="$1"; shift
    # 先发 SIGTERM，给 1 秒机会优雅退出，再发 SIGKILL 确保必然终止
    kill "$server_pid" 2>/dev/null || true
    for pid in "$@"; do kill "$pid" 2>/dev/null || true; done
    sleep 1
    kill -9 "$server_pid" 2>/dev/null || true
    for pid in "$@"; do kill -9 "$pid" 2>/dev/null || true; done
    wait "$server_pid" 2>/dev/null || true
    for pid in "$@"; do wait "$pid" 2>/dev/null || true; done
}

# 清理所有残留的 server/worker/client 进程（避免跨 session 孤儿进程干扰）
kill_strays() {
    pkill -9 -x server_main 2>/dev/null || true
    pkill -9 -x worker_main 2>/dev/null || true
    pkill -9 -x client_main 2>/dev/null || true
    sleep 1
}

metrics_val() {
    awk -F',' -v key="$1" '$1==key{print $2}' "$CLIENT_METRICS_FILE" | tr -d '[:space:]'
}

# 检查某 (slo, task_num, scheduler) 组合是否已在 sweep CSV 中
already_done() {
    local slo="$1" task="$2" sched="$3"
    awk -F',' -v s="$slo" -v t="$task" -v n="$sched" \
        'NR>1 && $1==s && $2==t && $3==n {found=1; exit} END{exit !found}' \
        "$SWEEP_FILE" 2>/dev/null
}

# ---- 统计总任务量与进度 ----
TOTAL_PAIRS=$(( ${#SLOS[@]} * ${#TASKS[@]} ))
PAIR_IDX=0

echo ""
echo "================================================================"
echo "  CocoServe Sweep Benchmark"
echo "  设备: mlu100×2 + mlu270×3   发送方式: burst"
echo "  SLO:  ${SLOS[*]}"
echo "  任务: ${TASKS[*]}"
echo "  重复次数: ${N_RUNS} runs/配置（取平均）"
echo "  输出: $SWEEP_FILE"
echo "================================================================"

# ---- 主循环 ----
for SLO_MS in "${SLOS[@]}"; do
    for TASK_NUM in "${TASKS[@]}"; do
        PAIR_IDX=$(( PAIR_IDX + 1 ))

        # 检查四个调度器是否全部已完成
        ALL_DONE=true
        for ID in 1 2 3 4; do
            NAME="${SCHED_NAME[$ID]}"
            if ! already_done "$SLO_MS" "$TASK_NUM" "$NAME"; then
                ALL_DONE=false
                break
            fi
        done
        if $ALL_DONE; then
            echo "[run_sweep] 跳过 SLO=${SLO_MS}ms TASK=${TASK_NUM}（已全部完成）"
            continue
        fi

        echo ""
        echo "----------------------------------------------------------------"
        echo "  [${PAIR_IDX}/${TOTAL_PAIRS}] SLO=${SLO_MS}ms  TASK=${TASK_NUM}"
        echo "----------------------------------------------------------------"

        for ID in 1 2 3 4; do
            NAME="${SCHED_NAME[$ID]}"

            # 单个调度器也支持续跑
            if already_done "$SLO_MS" "$TASK_NUM" "$NAME"; then
                echo "  [跳过] $NAME 已完成"
                continue
            fi

            echo ""
            echo "  Scheduler: $NAME (type=$ID)  SLO=${SLO_MS}ms  TASK=${TASK_NUM}"

            # ---- 多次重复运行，取平均 ----
            acc_total=0; acc_success=0; acc_tput=0
            acc_p50=0;   acc_p95=0;     acc_p99=0
            acc_avg_lat=0; acc_util=0
            valid_runs=0

            for ((run=1; run<=N_RUNS; run++)); do
                echo "  [run ${run}/${N_RUNS}]"

                # 每次启动前清理残留进程，防止孤儿进程占用端口
                kill_strays

                # 启动 server
                "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
                SERVER_PID=$!
                sleep "$SLEEP_START"

                if ! kill -0 "$SERVER_PID" 2>/dev/null; then
                    echo "  [ERROR] server_main 启动失败，跳过本次" >&2
                    continue
                fi

                # 启动 workers
                WORKER_PIDS=()
                for ((i=0; i<WORKER_NUM; i++)); do
                    "$BUILD/worker_main" "$SERVER_IP" "$PORT" \
                        "${DEVICE_NAMES[$i]}" "${DEVICE_COUNTS[$i]}" "$PROFILER" &
                    WORKER_PIDS+=($!)
                done
                sleep "$SLEEP_START"

                # 运行 client（阻塞），同时将输出保存到临时文件供指标解析
                CLIENT_METRICS_FILE="/tmp/cocoserve_client_$$.txt"
                set +e
                "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
                    "$SLO_MS" "$TASK_NUM" "$SEND_METHOD" "$WORKLOAD_CSV" \
                    2>&1 | tee "$CLIENT_METRICS_FILE"
                CLIENT_EXIT=${PIPESTATUS[0]}
                set -e

                if [[ $CLIENT_EXIT -ne 0 ]]; then
                    echo "  [WARNING] client_main 退出码 $CLIENT_EXIT" >&2
                fi

                if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
                    echo "  [WARNING] run ${run} 未检测到 metrics，跳过本次" >&2
                    stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
                    sleep 2
                    continue
                fi

                # 累加各项指标
                acc_total=$(( acc_total + $(metrics_val total_tasks) ))
                acc_success=$(( acc_success + $(metrics_val success_count) ))
                acc_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    + $(metrics_val effective_throughput)}")
                acc_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     + $(metrics_val latency_p50_ms)}")
                acc_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     + $(metrics_val latency_p95_ms)}")
                acc_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     + $(metrics_val latency_p99_ms)}")
                acc_avg_lat=$(awk "BEGIN{printf \"%.3f\", $acc_avg_lat + $(metrics_val latency_avg_ms)}")
                run_util="$(awk -F',' '/^\[WORKERS_BEGIN\]/{f=1;next} /^\[WORKERS_END\]/{f=0} f && $1!="worker_id" && NF>=4 {s+=$4; n++} END{if(n>0) printf "%.1f",s/n; else print "0.0"}' "$CLIENT_METRICS_FILE")"
                acc_util=$(awk "BEGIN{printf \"%.1f\", $acc_util + $run_util}")
                valid_runs=$(( valid_runs + 1 ))

                stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
                sleep 2
            done

            # ---- 写平均结果 ----
            if [[ $valid_runs -eq 0 ]]; then
                echo "  [ERROR] $NAME 所有 ${N_RUNS} 次运行均失败，记录零行" >&2
                echo "${SLO_MS},${TASK_NUM},${NAME},0,0,0,100,0,0,0,0,0,0" >> "$SWEEP_FILE"
                continue
            fi

            # goodput_pct 从累计 total/success 计算，而非对各次 pct 取平均
            avg_total=$(( acc_total   / valid_runs ))
            avg_success=$(( acc_success / valid_runs ))
            goodput_pct=$(awk "BEGIN{printf \"%.2f\", ($avg_success/$avg_total)*100}")
            slo_vio_pct=$(awk "BEGIN{printf \"%.2f\", 100-$goodput_pct}")
            avg_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    / $valid_runs}")
            avg_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     / $valid_runs}")
            avg_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     / $valid_runs}")
            avg_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     / $valid_runs}")
            avg_lat=$(awk     "BEGIN{printf \"%.3f\", $acc_avg_lat / $valid_runs}")
            avg_util=$(awk    "BEGIN{printf \"%.1f\", $acc_util    / $valid_runs}")

            # 追加到聚合 CSV
            echo "${SLO_MS},${TASK_NUM},${NAME},${avg_total},${avg_success},\
${goodput_pct},${slo_vio_pct},${avg_tput},${avg_p50},${avg_p95},${avg_p99},\
${avg_lat},${avg_util}" >> "$SWEEP_FILE"

            echo "  -> [avg ${valid_runs}/${N_RUNS}runs] goodput=${goodput_pct}%  util=${avg_util}%  p99=${avg_p99}ms"
        done
    done
done

# ================================================================
# Poisson（method=2）和 MMPP（method=3）速率扫描
# task_num 此处语义为 req/s 速率；测试窗口固定 60s
# ================================================================

RATES_RPS=(200 400 600 800 1000)   # req/s，覆盖轻载→接近满载
SEND_METHODS_RATE=(2 3)            # 2=MAF-stable(Poisson) 3=MAF-bursty(MMPP)
SLOS_RATE=("${SLOS[@]}")           # 复用顶部定义的 SLOS

declare -A SEND_METHOD_NAME
SEND_METHOD_NAME[2]="Poisson"
SEND_METHOD_NAME[3]="MMPP"

TOTAL_RATE_PAIRS=$(( ${#SLOS_RATE[@]} * ${#RATES_RPS[@]} * ${#SEND_METHODS_RATE[@]} ))
RATE_PAIR_IDX=0

echo ""
echo "================================================================"
echo "  Poisson / MMPP Rate Sweep"
echo "  发送模式: ${SEND_METHODS_RATE[*]} (2=Poisson 3=MMPP)"
echo "  速率(req/s): ${RATES_RPS[*]}"
echo "  SLO:  ${SLOS_RATE[*]}"
echo "  重复次数: ${N_RUNS} runs/配置"
echo "  输出: $SWEEP_FILE"
echo "================================================================"

for SEND_M in "${SEND_METHODS_RATE[@]}"; do
    MODE_NAME="${SEND_METHOD_NAME[$SEND_M]}"
    for SLO_MS in "${SLOS_RATE[@]}"; do
        for RATE in "${RATES_RPS[@]}"; do
            RATE_PAIR_IDX=$(( RATE_PAIR_IDX + 1 ))

            # 用 "rate_<RATE>_<MODE>" 作为 task_num 列标识，区分 burst 模式
            TASK_LABEL="${RATE}_${MODE_NAME}"

            # 检查四个调度器是否已全部完成
            ALL_DONE=true
            for ID in 1 2 3 4; do
                NAME="${SCHED_NAME[$ID]}"
                if ! already_done "$SLO_MS" "$TASK_LABEL" "$NAME"; then
                    ALL_DONE=false
                    break
                fi
            done
            if $ALL_DONE; then
                echo "[run_sweep] 跳过 mode=${MODE_NAME} SLO=${SLO_MS}ms RATE=${RATE}rps（已全部完成）"
                continue
            fi

            echo ""
            echo "----------------------------------------------------------------"
            echo "  [${RATE_PAIR_IDX}/${TOTAL_RATE_PAIRS}] mode=${MODE_NAME}  SLO=${SLO_MS}ms  RATE=${RATE}rps"
            echo "----------------------------------------------------------------"

            for ID in 1 2 3 4; do
                NAME="${SCHED_NAME[$ID]}"

                if already_done "$SLO_MS" "$TASK_LABEL" "$NAME"; then
                    echo "  [跳过] $NAME 已完成"
                    continue
                fi

                echo ""
                echo "  Scheduler: $NAME (type=$ID)  mode=${MODE_NAME}  SLO=${SLO_MS}ms  RATE=${RATE}rps"

                acc_total=0; acc_success=0; acc_tput=0
                acc_p50=0;   acc_p95=0;     acc_p99=0
                acc_avg_lat=0; acc_util=0
                valid_runs=0

                for ((run=1; run<=N_RUNS; run++)); do
                    echo "  [run ${run}/${N_RUNS}]"

                    kill_strays

                    "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
                    SERVER_PID=$!
                    sleep "$SLEEP_START"

                    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
                        echo "  [ERROR] server_main 启动失败，跳过本次" >&2
                        continue
                    fi

                    WORKER_PIDS=()
                    for ((i=0; i<WORKER_NUM; i++)); do
                        "$BUILD/worker_main" "$SERVER_IP" "$PORT" \
                            "${DEVICE_NAMES[$i]}" "${DEVICE_COUNTS[$i]}" "$PROFILER" &
                        WORKER_PIDS+=($!)
                    done
                    sleep "$SLEEP_START"

                    CLIENT_METRICS_FILE="/tmp/cocoserve_client_$$.txt"
                    set +e
                    "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
                        "$SLO_MS" "$RATE" "$SEND_M" "$WORKLOAD_CSV" \
                        2>&1 | tee "$CLIENT_METRICS_FILE"
                    CLIENT_EXIT=${PIPESTATUS[0]}
                    set -e

                    if [[ $CLIENT_EXIT -ne 0 ]]; then
                        echo "  [WARNING] client_main 退出码 $CLIENT_EXIT" >&2
                    fi

                    if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
                        echo "  [WARNING] run ${run} 未检测到 metrics，跳过本次" >&2
                        stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
                        sleep 2
                        continue
                    fi

                    acc_total=$(( acc_total + $(metrics_val total_tasks) ))
                    acc_success=$(( acc_success + $(metrics_val success_count) ))
                    acc_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    + $(metrics_val effective_throughput)}")
                    acc_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     + $(metrics_val latency_p50_ms)}")
                    acc_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     + $(metrics_val latency_p95_ms)}")
                    acc_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     + $(metrics_val latency_p99_ms)}")
                    acc_avg_lat=$(awk "BEGIN{printf \"%.3f\", $acc_avg_lat + $(metrics_val latency_avg_ms)}")
                    run_util="$(awk -F',' '/^\[WORKERS_BEGIN\]/{f=1;next} /^\[WORKERS_END\]/{f=0} f && $1!="worker_id" && NF>=4 {s+=$4; n++} END{if(n>0) printf "%.1f",s/n; else print "0.0"}' "$CLIENT_METRICS_FILE")"
                    acc_util=$(awk "BEGIN{printf \"%.1f\", $acc_util + $run_util}")
                    valid_runs=$(( valid_runs + 1 ))

                    stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
                    sleep 2
                done

                if [[ $valid_runs -eq 0 ]]; then
                    echo "  [ERROR] $NAME 所有 ${N_RUNS} 次运行均失败" >&2
                    echo "${SLO_MS},${TASK_LABEL},${NAME},0,0,0,100,0,0,0,0,0,0" >> "$SWEEP_FILE"
                    continue
                fi

                avg_total=$(( acc_total   / valid_runs ))
                avg_success=$(( acc_success / valid_runs ))
                goodput_pct=$(awk "BEGIN{printf \"%.2f\", ($avg_success/$avg_total)*100}")
                slo_vio_pct=$(awk "BEGIN{printf \"%.2f\", 100-$goodput_pct}")
                avg_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    / $valid_runs}")
                avg_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     / $valid_runs}")
                avg_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     / $valid_runs}")
                avg_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     / $valid_runs}")
                avg_lat=$(awk     "BEGIN{printf \"%.3f\", $acc_avg_lat / $valid_runs}")
                avg_util=$(awk    "BEGIN{printf \"%.1f\", $acc_util    / $valid_runs}")

                echo "${SLO_MS},${TASK_LABEL},${NAME},${avg_total},${avg_success},\
${goodput_pct},${slo_vio_pct},${avg_tput},${avg_p50},${avg_p95},${avg_p99},\
${avg_lat},${avg_util}" >> "$SWEEP_FILE"

                echo "  -> [avg ${valid_runs}/${N_RUNS}runs] goodput=${goodput_pct}%  util=${avg_util}%  p99=${avg_p99}ms"
            done
        done
    done
done

# ================================================================
# Trace-driven Sweep（method=2 Poisson / method=3 MMPP）
# 从 inputs/maf_per_second.csv 读取真实 per-second 速率
# task_num = 运行秒数（默认 60s = 1 分钟，与 method=2/3 一致）
# 需先运行：python3 scripts/gen_per_second_csv.py
# ================================================================

TRACE_CSV="${WORKLOAD_CSV:-inputs/maf_per_second.csv}"
TRACE_SECONDS="${TRACE_SECONDS:-60}"    # 默认 60s；可用 TRACE_SECONDS=3600 覆盖
TRACE_METHODS=(2 3)

declare -A TRACE_METHOD_NAME
TRACE_METHOD_NAME[2]="TracePoisson"
TRACE_METHOD_NAME[3]="TraceMMPP"

if [[ ! -f "$TRACE_CSV" ]]; then
    echo ""
    echo "[run_sweep] 跳过 trace-driven sweep：$TRACE_CSV 不存在"
    echo "  请先运行：python3 scripts/gen_per_second_csv.py"
else
    TOTAL_TRACE_PAIRS=$(( ${#SLOS[@]} * ${#TRACE_METHODS[@]} ))
    TRACE_PAIR_IDX=0

    echo ""
    echo "================================================================"
    echo "  Trace-driven Sweep (method=2 Poisson, method=3 MMPP)"
    echo "  Trace CSV: $TRACE_CSV  (每行=1秒到达数)"
    echo "  运行时长: ${TRACE_SECONDS}s  SLO: ${SLOS[*]}"
    echo "  重复次数: ${N_RUNS} runs/配置"
    echo "  输出: $SWEEP_FILE"
    echo "================================================================"

    for SEND_M in "${TRACE_METHODS[@]}"; do
        MODE_NAME="${TRACE_METHOD_NAME[$SEND_M]}"
        for SLO_MS in "${SLOS[@]}"; do
            TRACE_PAIR_IDX=$(( TRACE_PAIR_IDX + 1 ))
            TASK_LABEL="${MODE_NAME}_${TRACE_SECONDS}s"

            ALL_DONE=true
            for ID in 1 2 3 4; do
                NAME="${SCHED_NAME[$ID]}"
                if ! already_done "$SLO_MS" "$TASK_LABEL" "$NAME"; then
                    ALL_DONE=false
                    break
                fi
            done
            if $ALL_DONE; then
                echo "[run_sweep] 跳过 mode=${MODE_NAME} SLO=${SLO_MS}ms（已全部完成）"
                continue
            fi

            echo ""
            echo "----------------------------------------------------------------"
            echo "  [${TRACE_PAIR_IDX}/${TOTAL_TRACE_PAIRS}] mode=${MODE_NAME}  SLO=${SLO_MS}ms  duration=${TRACE_SECONDS}s"
            echo "----------------------------------------------------------------"

            for ID in 1 2 3 4; do
                NAME="${SCHED_NAME[$ID]}"

                if already_done "$SLO_MS" "$TASK_LABEL" "$NAME"; then
                    echo "  [跳过] $NAME 已完成"
                    continue
                fi

                echo ""
                echo "  Scheduler: $NAME (type=$ID)  mode=${MODE_NAME}  SLO=${SLO_MS}ms  ${TRACE_SECONDS}s"

                acc_total=0; acc_success=0; acc_tput=0
                acc_p50=0;   acc_p95=0;     acc_p99=0
                acc_avg_lat=0; acc_util=0
                valid_runs=0

                for ((run=1; run<=N_RUNS; run++)); do
                    echo "  [run ${run}/${N_RUNS}]"

                    kill_strays

                    "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
                    SERVER_PID=$!
                    sleep "$SLEEP_START"

                    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
                        echo "  [ERROR] server_main 启动失败，跳过本次" >&2
                        continue
                    fi

                    WORKER_PIDS=()
                    for ((i=0; i<WORKER_NUM; i++)); do
                        "$BUILD/worker_main" "$SERVER_IP" "$PORT" \
                            "${DEVICE_NAMES[$i]}" "${DEVICE_COUNTS[$i]}" "$PROFILER" &
                        WORKER_PIDS+=($!)
                    done
                    sleep "$SLEEP_START"

                    CLIENT_METRICS_FILE="/tmp/cocoserve_client_$$.txt"
                    set +e
                    "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
                        "$SLO_MS" "$TRACE_SECONDS" "$SEND_M" "$TRACE_CSV" \
                        2>&1 | tee "$CLIENT_METRICS_FILE"
                    CLIENT_EXIT=${PIPESTATUS[0]}
                    set -e

                    if [[ $CLIENT_EXIT -ne 0 ]]; then
                        echo "  [WARNING] client_main 退出码 $CLIENT_EXIT" >&2
                    fi

                    if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
                        echo "  [WARNING] run ${run} 未检测到 metrics，跳过本次" >&2
                        stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
                        sleep 2
                        continue
                    fi

                    acc_total=$(( acc_total + $(metrics_val total_tasks) ))
                    acc_success=$(( acc_success + $(metrics_val success_count) ))
                    acc_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    + $(metrics_val effective_throughput)}")
                    acc_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     + $(metrics_val latency_p50_ms)}")
                    acc_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     + $(metrics_val latency_p95_ms)}")
                    acc_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     + $(metrics_val latency_p99_ms)}")
                    acc_avg_lat=$(awk "BEGIN{printf \"%.3f\", $acc_avg_lat + $(metrics_val latency_avg_ms)}")
                    run_util="$(awk -F',' '/^\[WORKERS_BEGIN\]/{f=1;next} /^\[WORKERS_END\]/{f=0} f && $1!="worker_id" && NF>=4 {s+=$4; n++} END{if(n>0) printf "%.1f",s/n; else print "0.0"}' "$CLIENT_METRICS_FILE")"
                    acc_util=$(awk "BEGIN{printf \"%.1f\", $acc_util + $run_util}")
                    valid_runs=$(( valid_runs + 1 ))

                    stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
                    sleep 2
                done

                if [[ $valid_runs -eq 0 ]]; then
                    echo "  [ERROR] $NAME 所有 ${N_RUNS} 次运行均失败" >&2
                    echo "${SLO_MS},${TASK_LABEL},${NAME},0,0,0,100,0,0,0,0,0,0" >> "$SWEEP_FILE"
                    continue
                fi

                avg_total=$(( acc_total   / valid_runs ))
                avg_success=$(( acc_success / valid_runs ))
                goodput_pct=$(awk "BEGIN{printf \"%.2f\", ($avg_success/$avg_total)*100}")
                slo_vio_pct=$(awk "BEGIN{printf \"%.2f\", 100-$goodput_pct}")
                avg_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    / $valid_runs}")
                avg_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     / $valid_runs}")
                avg_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     / $valid_runs}")
                avg_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     / $valid_runs}")
                avg_lat=$(awk     "BEGIN{printf \"%.3f\", $acc_avg_lat / $valid_runs}")
                avg_util=$(awk    "BEGIN{printf \"%.1f\", $acc_util    / $valid_runs}")

                echo "${SLO_MS},${TASK_LABEL},${NAME},${avg_total},${avg_success},\
${goodput_pct},${slo_vio_pct},${avg_tput},${avg_p50},${avg_p95},${avg_p99},\
${avg_lat},${avg_util}" >> "$SWEEP_FILE"

                echo "  -> [avg ${valid_runs}/${N_RUNS}runs] goodput=${goodput_pct}%  util=${avg_util}%  p99=${avg_p99}ms"
            done
        done
    done
fi

echo ""
echo "================================================================"
echo "  Sweep 完成！结果文件：$SWEEP_FILE"
echo "  共 $(awk 'NR>1' "$SWEEP_FILE" | wc -l) 行数据"
echo "  运行绘图脚本："
echo "    python3 scripts/plot_sweep.py $SWEEP_FILE"
echo "================================================================"
