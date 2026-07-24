#!/usr/bin/env bash
# scripts/run_benchmark.sh
#
#how to run:
#./scripts/run_benchmark.sh 1 mlu100 3 500 2000 1
#./scripts/run_benchmark.sh 2 mlu100 3 mlu270 2 500 2000 1
# 对比四种调度器（Clockwork / Proteus / Shepherd / CocoServe）的性能指标。
# 对每个调度器依次启动 server + workers，运行 client，
# 并最终将各调度器指标汇总到 outputs/comparison_<TIMESTAMP>.csv。
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/run_benchmark.sh <worker_num> \
#       <device1> <count1> [<device2> <count2> ...] \
#       <slo_ms> <task_num> <send_method>
#   task_num semantics:
#     method 1 = total tasks, method 2/3 = replay seconds
#   send_method:
#     1 = burst, 2 = exact replay from Poisson trace CSV,
#     3 = exact replay from MMPP trace CSV
#   WORKLOAD_CSV for method 2/3:
#     one integer per line, one line per second
#
# 示例：
#   ./scripts/run_benchmark.sh 1 mlu100 3 500 2000 1
#   ./scripts/run_benchmark.sh 2 mlu100 3 mlu270 2 500 2000 1
#
# 位置参数：
#   worker_num    : 设备组数量（后续的 device/count 对数）
#   device# count#: 设备类型名称 及 该类型的 worker 数量（重复 worker_num 次）
#   slo_ms        : 请求 SLO（毫秒）
#   task_num      : 发送的任务总数
#   send_method   : 发送方式（1=burst, 2=trace_poisson, 3=trace_mmpp）
#
# 可通过环境变量覆盖的可选参数：
#   PORT          (默认 19900)
#   SERVER_IP     (默认 127.0.0.1)
#   PROFILER      (默认 config/profiler.csv)
#   IMAGE_PATH    (默认 /dev/null)
#   BUILD         (默认 ./build)
#   WORKLOAD_CSV  (默认 inputs/workload_sample.csv)
#   SLEEP_START   (默认 2，等待 server/worker 启动的秒数)

set -euo pipefail

# ---- 切换到项目根目录 ----
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

# ---- 可选环境变量参数 ----
BUILD="${BUILD:-./build}"
PORT="${PORT:-19901}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
WORKLOAD_CSV="${WORKLOAD_CSV:-inputs/workload_sample.csv}"
SLEEP_START="${SLEEP_START:-2}"
SCHED_IDS="${SCHED_IDS:-1 2 3 4}"

# ---- 位置参数解析 ----
if [[ $# -lt 4 ]]; then
    sed -n '2,45p' "$0" | sed 's/^# \?//'
    echo ""
    echo "ERROR: 参数不足" >&2
    exit 1
fi

WORKER_NUM="$1"; shift

# 检查后续是否有足够的 device/count 对 + 3 个尾部参数
REQUIRED=$(( WORKER_NUM * 2 + 3 ))
if [[ $# -lt $REQUIRED ]]; then
    echo "ERROR: worker_num=$WORKER_NUM 需要 $((WORKER_NUM*2)) 个 device/count 参数，" \
         "再加 slo_ms task_num send_method，共 $REQUIRED 个，但只提供了 $# 个。" >&2
    exit 1
fi

DEVICE_NAMES=()
DEVICE_COUNTS=()
for ((i=0; i<WORKER_NUM; i++)); do
    DEVICE_NAMES+=("$1")
    DEVICE_COUNTS+=("$2")
    shift 2
done

SLO_MS="$1"
TASK_NUM="$2"
SEND_METHOD="$3"

# ---- 调度器 ID → 名称映射 ----
declare -A SCHED_NAME
SCHED_NAME[1]="Clockwork"
SCHED_NAME[2]="Proteus"
SCHED_NAME[3]="Shepherd"
SCHED_NAME[4]="CocoServe"
SCHED_NAME[9]="CocoServeHerdILP"

# ---- 检查二进制是否存在 ----
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_benchmark] ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2
        exit 1
    fi
done

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
COMPARISON="${COMPARISON_OUT:-/tmp/cocoserve_comparison_${TIMESTAMP}_$$.csv}"
mkdir -p "$(dirname "$COMPARISON")"

# ---- 写 CSV 表头 ----
echo "scheduler,total_tasks,success_count,executed_count,executed_slo_miss_count,\
rejected_count,missing_count,goodput_pct,slo_violation_pct,throughput_rps,\
latency_p25_ms,latency_p50_ms,latency_p75_ms,latency_p95_ms,\
latency_p99_ms,latency_avg_ms,avg_utilization_pct" > "$COMPARISON"

# ---- 辅助：停止后台进程 ----
stop_processes() {
    local server_pid="$1"; shift
    kill "$server_pid" 2>/dev/null || true
    for pid in "$@"; do
        kill "$pid" 2>/dev/null || true
    done
    wait "$server_pid" 2>/dev/null || true
    for pid in "$@"; do
        wait "$pid" 2>/dev/null || true
    done
}

# ---- 清理端口上的残留进程 ----
# 每条命令独立加 || true，不修改全局 set -e 状态
# 使用 pkill -9 (SIGKILL) 确保立即终止，sleep 2 给内核足够时间释放端口
kill_port() {
    local port="$1"
    if command -v fuser &>/dev/null; then
        fuser -k "${port}/tcp" 2>/dev/null || true
    fi
    pkill -9 -f "server_main $port"  2>/dev/null || true
    pkill -9 -f "worker_main.*$port" 2>/dev/null || true
    sleep 2
}

# ---- Ctrl+C / SIGTERM 时清理子进程（不注册 EXIT，避免与 set -e 交互） ----
_CLEANUP_SERVER_PID=""
_CLEANUP_WORKER_PIDS=()
_cleanup_signal() {
    trap - INT TERM
    # kill_port: use per-command || true instead
    [[ -n "$_CLEANUP_SERVER_PID" ]] && kill "$_CLEANUP_SERVER_PID" 2>/dev/null
    local _pid
    for _pid in "${_CLEANUP_WORKER_PIDS[@]}"; do
        kill "$_pid" 2>/dev/null
    done
    kill_port "$PORT"
    exit 130
}
trap '_cleanup_signal' INT TERM

# ---- 解析 client 标准输出中某个 metric 的 value ----
metrics_val() {
    awk -F',' -v key="$1" '$1==key{print $2}' "$CLIENT_METRICS_FILE" | tr -d '[:space:]'
}

# ---- 打印设备组信息 ----
device_info() {
    local parts=()
    for ((i=0; i<WORKER_NUM; i++)); do
        parts+=("${DEVICE_NAMES[$i]}x${DEVICE_COUNTS[$i]}")
    done
    local IFS=', '
    echo "${parts[*]}"
}

# ---- 依次运行五个调度器 ----
for ID in $SCHED_IDS; do
    NAME="${SCHED_NAME[$ID]}"

    echo ""
    echo "========================================================"
    echo "  Scheduler : $NAME  (type=$ID)"
    echo "  Devices   : $(device_info)"
    echo "  Tasks=$TASK_NUM  SLO=${SLO_MS}ms  SendMethod=$SEND_METHOD"
    echo "========================================================"

    # 启动 server 前先清理端口上的残留进程
    kill_port "$PORT"

    # 启动 server（后台）
    "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
    SERVER_PID=$!
    _CLEANUP_SERVER_PID=$SERVER_PID
    _CLEANUP_WORKER_PIDS=()
    sleep "$SLEEP_START"

    # 确认 server 仍在运行
    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "[run_benchmark] ERROR: server_main failed to start for scheduler $NAME" >&2
        echo "$NAME,0,0,0,0,0,0,0,100,0,0,0,0,0,0,0,0" >> "$COMPARISON"
        kill_port "$PORT"
        continue
    fi

    # 启动 workers（每个设备组单次调用，第 4 参数为 count）
    WORKER_PIDS=()
    for ((i=0; i<WORKER_NUM; i++)); do
        "$BUILD/worker_main" "$SERVER_IP" "$PORT" \
            "${DEVICE_NAMES[$i]}" "${DEVICE_COUNTS[$i]}" "$PROFILER" &
        WORKER_PIDS+=($!)
        _CLEANUP_WORKER_PIDS+=($!)
    done
    sleep "$SLEEP_START"

    # 运行 client（阻塞直到完成），同时将输出保存到临时文件供指标解析
    CLIENT_METRICS_FILE="/tmp/cocoserve_client_$$.txt"
    # kill_port: use per-command || true instead
    "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
        "$SLO_MS" "$TASK_NUM" "$SEND_METHOD" "$WORKLOAD_CSV" \
        2>&1 | tee "$CLIENT_METRICS_FILE"
    CLIENT_EXIT=${PIPESTATUS[0]}
    set -e

    if [[ $CLIENT_EXIT -ne 0 ]]; then
        echo "[run_benchmark] WARNING: client_main exited with code $CLIENT_EXIT" >&2
    fi

    # 验证 client 是否成功输出了指标
    if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
        echo "[run_benchmark] WARNING: no metrics detected for $NAME" >&2
        echo "$NAME,0,0,0,0,0,0,0,100,0,0,0,0,0,0,0,0" >> "$COMPARISON"
        stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
        sleep 2
        continue
    fi

    # 提取指标
    total="$(metrics_val total_tasks)"
    success="$(metrics_val success_count)"
    executed="$(metrics_val executed_count)"
    executed_miss="$(metrics_val executed_slo_miss_count)"
    rejected="$(metrics_val rejected_count)"
    missing="$(metrics_val missing_count)"
    tput="$(metrics_val effective_throughput)"
    p25="$(metrics_val latency_p25_ms)"
    p50="$(metrics_val latency_p50_ms)"
    p75="$(metrics_val latency_p75_ms)"
    p95="$(metrics_val latency_p95_ms)"
    p99="$(metrics_val latency_p99_ms)"
    avg_lat="$(metrics_val latency_avg_ms)"

    # goodput_pct / slo_violation_pct（优先从输出读，否则计算）
    goodput_pct="$(metrics_val goodput_pct)"
    slo_vio_pct="$(metrics_val slo_violation_pct)"
    if [[ -z "$goodput_pct" ]] && [[ "${total:-0}" -gt 0 ]]; then
        goodput_pct="$(awk "BEGIN{printf \"%.2f\", (${success:-0}/${total})*100}")"
        slo_vio_pct="$(awk "BEGIN{printf \"%.2f\", ((${total}-${success:-0})/${total})*100}")"
    fi

    # 平均 utilization（从 client 输出的 WORKERS 块中计算）
    avg_util="$(awk -F',' '/^\[WORKERS_BEGIN\]/{f=1;next} /^\[WORKERS_END\]/{f=0} f && $1!="worker_id" && NF>=4 {s+=$4; n++} END{if(n>0) printf "%.1f",s/n; else print "0.0"}' "$CLIENT_METRICS_FILE")"

    # 写一行到对比 CSV
    echo "$NAME,$total,${success:-0},${executed:-0},${executed_miss:-0},\
${rejected:-0},${missing:-0},${goodput_pct:-0},${slo_vio_pct:-100},\
$tput,$p25,$p50,$p75,$p95,$p99,$avg_lat,$avg_util" >> "$COMPARISON"

    echo "  -> goodput=${goodput_pct:-0}%  util=${avg_util}%  p99=${p99}ms"

    # 停止 server + workers
    stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
    _CLEANUP_SERVER_PID=""
    _CLEANUP_WORKER_PIDS=()
    sleep 2
done

echo ""
echo "========================================================"
echo "  对比结果汇总如下"
echo "========================================================"
echo ""
if command -v column &>/dev/null; then
    column -t -s ',' "$COMPARISON" || true || true
else
    cat "$COMPARISON"
fi
