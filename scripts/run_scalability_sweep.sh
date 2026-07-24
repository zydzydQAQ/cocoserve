#!/usr/bin/env bash
# scripts/run_scalability_sweep.sh
#
# 调度器可扩展性实验：固定负载下扫描 worker 数量（# Workers），
# 记录四种调度器（Clockwork / Proteus / Shepherd / CocoServe）的吞吐量（goodput）。
# 产出结果可直接用于复现论文 Figure 10 风格的 Goodput vs # Workers 图。
#
# X轴: worker 数量（WORKER_COUNTS）
# Y轴: goodput_rps（单位 req/s，在 SLO 内完成的请求数/秒）
# 工作负载:
#   send_method=2 → MAF-stable（Poisson trace）
#   send_method=3 → MAF-bursty（MMPP trace）
#   send_method=1 → burst（饱和测试，无负载上限；此时 task_num = W × TASKS_PER_WORKER）
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/run_scalability_sweep.sh
#
# 可通过环境变量覆盖的可选参数：
#   WORKER_COUNTS      : 空格分隔的 worker 数量列表（默认 "10 25 50 100 150 200 250 300 400"）
#   DEVICE             : 设备类型名称（默认 mlu100；需存在于 profiler.csv）
#   SEND_METHODS       : 发送方式列表（默认 "2 3"；1=burst, 2=Poisson, 3=MMPP）
#   TRACE_POISSON      : Poisson trace CSV 路径（默认 inputs/generated_workloads/poisson/maf_peak30_32k.csv）
#   TRACE_MMPP         : MMPP trace CSV 路径（默认 inputs/generated_workloads/mmpp/maf_peak30_32k.csv）
#   TASKS_PER_WORKER   : burst 模式每 worker 的任务数（默认 1000，仅 send_method=1 时使用）
#   SLO_MS             : 请求 SLO 毫秒数（默认 250）
#   N_RUNS             : 每配置重复运行次数，结果取平均（默认 3）
#   SCALABILITY_FILE   : 续跑时指定已有 CSV 路径
#   BUILD              : 构建目录（默认 ./build）
#   PORT               : 端口号（默认 19901）
#   SERVER_IP          : 服务器 IP（默认 127.0.0.1）
#   PROFILER           : profiler CSV 路径（默认 config/profiler.csv）
#   IMAGE_PATH         : 图片路径（默认 /dev/null）
#   SLEEP_START        : server/worker 启动等待秒数（默认 2）
#
# 示例：
#   # 默认：Poisson + MMPP，10~400 workers，每配置 3 次平均
#   ./scripts/run_scalability_sweep.sh
#
#   # 仅 burst 模式，快速验证
#   SEND_METHODS="1" N_RUNS=1 WORKER_COUNTS="10 50 100" ./scripts/run_scalability_sweep.sh
#
#   # 续跑已有文件
#   SCALABILITY_FILE=outputs/scalability/scalability_20260327_120000.csv ./scripts/run_scalability_sweep.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

# ── 环境变量 ──────────────────────────────────────────────────────────────
BUILD="${BUILD:-./build}"
PORT="${PORT:-19901}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-2}"
N_RUNS="${N_RUNS:-3}"
SLO_MS="${SLO_MS:-250}"
DEVICE="${DEVICE:-mlu100}"
TASKS_PER_WORKER="${TASKS_PER_WORKER:-1000}"

# 从环境变量解析数组（空格分隔字符串）
IFS=' ' read -r -a WORKER_COUNTS <<< "${WORKER_COUNTS:-10 25 50 100 150 200 250 300 400}"
IFS=' ' read -r -a SEND_METHODS  <<< "${SEND_METHODS:-2 3}"

TRACE_POISSON="${TRACE_POISSON:-inputs/generated_workloads/poisson/maf_peak30_32k.csv}"
TRACE_MMPP="${TRACE_MMPP:-inputs/generated_workloads/mmpp/maf_peak30_32k.csv}"

# ── 调度器 / 发送方式名称映射 ─────────────────────────────────────────────
declare -A SCHED_NAME
SCHED_NAME[1]="Clockwork"
SCHED_NAME[2]="Proteus"
SCHED_NAME[3]="Shepherd"
SCHED_NAME[4]="CocoServe"

declare -A METHOD_LABEL
METHOD_LABEL[1]="burst"
METHOD_LABEL[2]="Poisson"
METHOD_LABEL[3]="MMPP"

# ── 检查二进制 ────────────────────────────────────────────────────────────
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_scalability_sweep] ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2
        exit 1
    fi
done

OUTPUT_DIR="outputs/scalability"
mkdir -p "$OUTPUT_DIR"

# ── 定位或新建 scalability CSV（断点续跑支持）────────────────────────────
HEADER="worker_count,workload_type,scheduler,goodput_rps,success_count,total_tasks,\
goodput_pct,avg_utilization_pct,latency_p50_ms,latency_p95_ms,latency_p99_ms,latency_avg_ms"

if [[ -n "${SCALABILITY_FILE:-}" ]]; then
    if [[ ! -f "$SCALABILITY_FILE" ]]; then
        echo "[run_scalability_sweep] ERROR: SCALABILITY_FILE '$SCALABILITY_FILE' not found." >&2
        exit 1
    fi
    echo "[run_scalability_sweep] 续跑模式：$SCALABILITY_FILE"
else
    LATEST="$(ls -t "$OUTPUT_DIR"/scalability_*.csv 2>/dev/null | head -1 || true)"
    if [[ -n "$LATEST" ]]; then
        echo "[run_scalability_sweep] 发现已有文件: $LATEST，自动续跑。"
        echo "[run_scalability_sweep] 如需全新运行，请删除该文件后重试。"
        SCALABILITY_FILE="$LATEST"
    else
        TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
        SCALABILITY_FILE="$OUTPUT_DIR/scalability_${TIMESTAMP}.csv"
        echo "$HEADER" > "$SCALABILITY_FILE"
        echo "[run_scalability_sweep] 新建结果文件: $SCALABILITY_FILE"
    fi
fi

# ── 辅助函数 ─────────────────────────────────────────────────────────────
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

# 检查 (worker_count, workload_type, scheduler) 是否已完成
already_done() {
    local wc="$1" wt="$2" sched="$3"
    awk -F',' -v w="$wc" -v t="$wt" -v s="$sched" \
        'NR>1 && $1==w && $2==t && $3==s {found=1; exit} END{exit !found}' \
        "$SCALABILITY_FILE" 2>/dev/null
}

# ── 打印实验概况 ──────────────────────────────────────────────────────────
echo ""
echo "================================================================"
echo "  Scheduler Scalability Sweep  (Figure 10 style)"
echo "  X-axis (Workers) : ${WORKER_COUNTS[*]}"
echo "  Workloads        : ${SEND_METHODS[*]}"
echo "  Device           : $DEVICE"
echo "  SLO              : ${SLO_MS}ms    N_RUNS: ${N_RUNS}"
echo "  Trace Poisson    : $TRACE_POISSON"
echo "  Trace MMPP       : $TRACE_MMPP"
echo "  Output           : $SCALABILITY_FILE"
echo "================================================================"

CLIENT_METRICS_FILE="/tmp/cocoserve_scalability_$$.txt"
trap 'rm -f "$CLIENT_METRICS_FILE"' EXIT

TOTAL_CONFIGS=$(( ${#WORKER_COUNTS[@]} * ${#SEND_METHODS[@]} ))
CONFIG_IDX=0

# ── 主循环 ────────────────────────────────────────────────────────────────
for W in "${WORKER_COUNTS[@]}"; do
    for SEND_M in "${SEND_METHODS[@]}"; do
        CONFIG_IDX=$(( CONFIG_IDX + 1 ))
        WTYPE="${METHOD_LABEL[$SEND_M]}"

        # 根据发送方式确定 task_num 和 WORKLOAD_CSV
        case "$SEND_M" in
            1)
                # burst 模式：task_num = 总任务数，WORKLOAD_CSV 不使用
                TASK_NUM=$(( W * TASKS_PER_WORKER ))
                WORKLOAD_CSV="$TRACE_POISSON"  # placeholder；burst 不读取
                ;;
            2)
                # Poisson trace：task_num = trace 持续秒数
                if [[ ! -f "$TRACE_POISSON" ]]; then
                    echo "[run_scalability_sweep] ERROR: TRACE_POISSON not found: $TRACE_POISSON" >&2
                    exit 1
                fi
                TASK_NUM="$(awk 'NF {count++} END {print count+0}' "$TRACE_POISSON")"
                WORKLOAD_CSV="$TRACE_POISSON"
                ;;
            3)
                # MMPP trace：task_num = trace 持续秒数
                if [[ ! -f "$TRACE_MMPP" ]]; then
                    echo "[run_scalability_sweep] ERROR: TRACE_MMPP not found: $TRACE_MMPP" >&2
                    exit 1
                fi
                TASK_NUM="$(awk 'NF {count++} END {print count+0}' "$TRACE_MMPP")"
                WORKLOAD_CSV="$TRACE_MMPP"
                ;;
            *)
                echo "[run_scalability_sweep] ERROR: 不支持的 SEND_METHOD=$SEND_M" >&2
                exit 1
                ;;
        esac

        echo ""
        echo "================================================================"
        echo "  [${CONFIG_IDX}/${TOTAL_CONFIGS}]  Workers=${W}  Workload=${WTYPE}  task_num=${TASK_NUM}"
        echo "================================================================"

        # 检查此 (W, WTYPE) 下四个调度器是否均已完成
        ALL_DONE=true
        for ID in 1 2 3 4; do
            if ! already_done "$W" "$WTYPE" "${SCHED_NAME[$ID]}"; then
                ALL_DONE=false
                break
            fi
        done
        if $ALL_DONE; then
            echo "  [跳过] Workers=${W} Workload=${WTYPE} 已全部完成"
            continue
        fi

        for ID in 1 2 3 4; do
            NAME="${SCHED_NAME[$ID]}"

            if already_done "$W" "$WTYPE" "$NAME"; then
                echo "  [跳过] $NAME 已完成"
                continue
            fi

            echo ""
            echo "  Scheduler: $NAME (type=${ID})  Workers=${W}  Workload=${WTYPE}"

            acc_total=0; acc_success=0; acc_tput=0
            acc_p50=0; acc_p95=0; acc_p99=0
            acc_avg_lat=0; acc_util=0
            valid_runs=0

            for ((run=1; run<=N_RUNS; run++)); do
                echo "  [run ${run}/${N_RUNS}]"

                kill_strays

                # 启动 server
                "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
                SERVER_PID=$!
                sleep "$SLEEP_START"

                if ! kill -0 "$SERVER_PID" 2>/dev/null; then
                    echo "  [ERROR] server_main 启动失败，跳过本次" >&2
                    continue
                fi

                # 启动 worker（单组，count=W 表示 W 个模拟 worker）
                "$BUILD/worker_main" "$SERVER_IP" "$PORT" "$DEVICE" "$W" "$PROFILER" &
                WORKER_PID=$!
                sleep "$SLEEP_START"

                # 运行 client（阻塞）
                set +e
                "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
                    "$SLO_MS" "$TASK_NUM" "$SEND_M" "$WORKLOAD_CSV" \
                    2>&1 | tee "$CLIENT_METRICS_FILE"
                CLIENT_EXIT=${PIPESTATUS[0]}
                set -e

                if [[ $CLIENT_EXIT -ne 0 ]]; then
                    echo "  [WARNING] client_main 退出码 $CLIENT_EXIT" >&2
                fi

                if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
                    echo "  [WARNING] run ${run} 未检测到 metrics，跳过" >&2
                    stop_processes "$SERVER_PID" "$WORKER_PID"
                    sleep 2
                    continue
                fi

                # 累加指标
                acc_total=$(( acc_total + $(metrics_val total_tasks) ))
                acc_success=$(( acc_success + $(metrics_val success_count) ))
                acc_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    + $(metrics_val effective_throughput)}")
                acc_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     + $(metrics_val latency_p50_ms)}")
                acc_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     + $(metrics_val latency_p95_ms)}")
                acc_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     + $(metrics_val latency_p99_ms)}")
                acc_avg_lat=$(awk "BEGIN{printf \"%.3f\", $acc_avg_lat + $(metrics_val latency_avg_ms)}")
                run_util="$(awk -F',' \
                    '/^\[WORKERS_BEGIN\]/{f=1;next} /^\[WORKERS_END\]/{f=0} \
                     f && $1!="worker_id" && NF>=4 {s+=$4; n++} \
                     END{if(n>0) printf "%.1f",s/n; else print "0.0"}' \
                    "$CLIENT_METRICS_FILE")"
                acc_util=$(awk "BEGIN{printf \"%.1f\", $acc_util + $run_util}")
                valid_runs=$(( valid_runs + 1 ))

                stop_processes "$SERVER_PID" "$WORKER_PID"
                sleep 2
            done

            # ── 写平均结果 ────────────────────────────────────────────────
            if [[ $valid_runs -eq 0 ]]; then
                echo "  [ERROR] $NAME 所有 ${N_RUNS} 次运行均失败，记录零行" >&2
                echo "$W,$WTYPE,$NAME,0,0,0,0,0,0,0,0,0" >> "$SCALABILITY_FILE"
                continue
            fi

            avg_total=$(( acc_total   / valid_runs ))
            avg_success=$(( acc_success / valid_runs ))
            goodput_pct=$(awk "BEGIN{printf \"%.2f\", ($avg_success > 0 && $avg_total > 0) ? ($avg_success/$avg_total)*100 : 0}")
            avg_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    / $valid_runs}")
            avg_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     / $valid_runs}")
            avg_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     / $valid_runs}")
            avg_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     / $valid_runs}")
            avg_lat=$(awk     "BEGIN{printf \"%.3f\", $acc_avg_lat / $valid_runs}")
            avg_util=$(awk    "BEGIN{printf \"%.1f\", $acc_util    / $valid_runs}")

            echo "$W,$WTYPE,$NAME,$avg_tput,$avg_success,$avg_total,\
$goodput_pct,$avg_util,$avg_p50,$avg_p95,$avg_p99,$avg_lat" >> "$SCALABILITY_FILE"

            echo "  -> [avg ${valid_runs}/${N_RUNS}runs] goodput=${goodput_pct}%  tput=${avg_tput} req/s  util=${avg_util}%  p99=${avg_p99}ms"
        done
    done
done

# ── 完成汇总 ─────────────────────────────────────────────────────────────
echo ""
echo "================================================================"
echo "  Scalability sweep 完成！结果: $SCALABILITY_FILE"
echo "  共 $(awk 'NR>1' "$SCALABILITY_FILE" | wc -l) 行数据"
echo "  绘图命令："
echo "    python3 scripts/plot_scalability.py $SCALABILITY_FILE"
echo "================================================================"
