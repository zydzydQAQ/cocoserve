#!/usr/bin/env bash
# scripts/run_benchmark_energy.sh
#
# run_benchmark.sh 的能耗版本：与原版完全相同，但额外将每个调度器的
# 完整 client stdout（含 [ENERGY_SERIES_BEGIN] 块）保存到独立文件，
# 供 run_energy_benchmark.sh 进行能耗计算。
#
# 额外环境变量：
#   CLIENT_LOG_PREFIX  每个调度器的 client 日志路径前缀；
#                      实际写入 <prefix>_<SchedulerName>.txt
#                      （若未设置则不保存）
#
# 其余参数、环境变量与 run_benchmark.sh 完全相同。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

BUILD="${BUILD:-./build}"
PORT="${PORT:-19901}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
WORKLOAD_CSV="${WORKLOAD_CSV:-inputs/workload_sample.csv}"
SLEEP_START="${SLEEP_START:-2}"
CLIENT_LOG_PREFIX="${CLIENT_LOG_PREFIX:-}"

if [[ $# -lt 4 ]]; then
    echo "ERROR: 参数不足" >&2
    exit 1
fi

WORKER_NUM="$1"; shift

REQUIRED=$(( WORKER_NUM * 2 + 3 ))
if [[ $# -lt $REQUIRED ]]; then
    echo "ERROR: 需要 $REQUIRED 个参数，但只提供了 $#。" >&2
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

declare -A SCHED_NAME
SCHED_NAME[1]="Clockwork"
SCHED_NAME[2]="Proteus"
SCHED_NAME[3]="Shepherd"
SCHED_NAME[4]="CocoServe"

for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_benchmark_energy] ERROR: $BUILD/$BIN not found." >&2
        exit 1
    fi
done

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
COMPARISON="${COMPARISON_OUT:-/tmp/cocoserve_energy_comparison_${TIMESTAMP}_$$.csv}"
mkdir -p "$(dirname "$COMPARISON")"

echo "scheduler,total_tasks,success_count,goodput_pct,slo_violation_pct,\
throughput_rps,latency_p25_ms,latency_p50_ms,latency_p75_ms,latency_p95_ms,\
latency_p99_ms,latency_avg_ms,avg_utilization_pct" > "$COMPARISON"

stop_processes() {
    local server_pid="$1"; shift
    kill "$server_pid" 2>/dev/null || true
    for pid in "$@"; do kill "$pid" 2>/dev/null || true; done
    wait "$server_pid" 2>/dev/null || true
    for pid in "$@"; do wait "$pid" 2>/dev/null || true; done
}

# 清理端口上残留的 server/worker 进程，避免 "Address already in use"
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

# Ctrl+C / SIGTERM 时清理后台子进程（不注册 EXIT，避免与 set -e 交互）
_CLEANUP_SERVER_PID=""
_CLEANUP_WORKER_PIDS=()
_cleanup_signal() {
    trap - INT TERM
    set +e
    [[ -n "$_CLEANUP_SERVER_PID" ]] && kill "$_CLEANUP_SERVER_PID" 2>/dev/null
    local _pid
    for _pid in "${_CLEANUP_WORKER_PIDS[@]}"; do
        kill "$_pid" 2>/dev/null
    done
    kill_port "$PORT"
    exit 130
}
trap '_cleanup_signal' INT TERM

metrics_val() {
    awk -F',' -v key="$1" '$1==key{print $2}' "$CLIENT_METRICS_FILE" | tr -d '[:space:]'
}

device_info() {
    local parts=()
    for ((i=0; i<WORKER_NUM; i++)); do
        parts+=("${DEVICE_NAMES[$i]}×${DEVICE_COUNTS[$i]}")
    done
    local IFS=', '
    echo "${parts[*]}"
}

for ID in 1 2 3 4; do
    NAME="${SCHED_NAME[$ID]}"

    echo ""
    echo "========================================================"
    echo "  Scheduler : $NAME  (type=$ID)"
    echo "  Devices   : $(device_info)"
    echo "  Tasks=$TASK_NUM  SLO=${SLO_MS}ms  SendMethod=$SEND_METHOD"
    echo "========================================================"

    # 启动前确保端口空闲
    kill_port "$PORT"

    "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
    SERVER_PID=$!
    _CLEANUP_SERVER_PID=$SERVER_PID
    _CLEANUP_WORKER_PIDS=()
    sleep "$SLEEP_START"

    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "[run_benchmark_energy] ERROR: server_main failed for $NAME" >&2
        echo "$NAME,0,0,0,100,0,0,0,0,0,0,0,0" >> "$COMPARISON"
        kill_port "$PORT"
        continue
    fi

    WORKER_PIDS=()
    for ((i=0; i<WORKER_NUM; i++)); do
        "$BUILD/worker_main" "$SERVER_IP" "$PORT" \
            "${DEVICE_NAMES[$i]}" "${DEVICE_COUNTS[$i]}" "$PROFILER" &
        WORKER_PIDS+=($!)
        _CLEANUP_WORKER_PIDS+=($!)
    done
    sleep "$SLEEP_START"

    CLIENT_METRICS_FILE="/tmp/cocoserve_energy_client_${$}_${NAME}.txt"

    # 运行 client，同时将完整输出（含 ENERGY_SERIES 块）保存到文件
    set +e
    "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
        "$SLO_MS" "$TASK_NUM" "$SEND_METHOD" "$WORKLOAD_CSV" \
        2>&1 | tee "$CLIENT_METRICS_FILE"
    CLIENT_EXIT=${PIPESTATUS[0]}
    set -e

    # 若设置了 CLIENT_LOG_PREFIX，额外保存一份按调度器命名的日志
    if [[ -n "$CLIENT_LOG_PREFIX" ]]; then
        cp "$CLIENT_METRICS_FILE" "${CLIENT_LOG_PREFIX}_${NAME}.txt"
    fi

    if [[ $CLIENT_EXIT -ne 0 ]]; then
        echo "[run_benchmark_energy] WARNING: client_main exited $CLIENT_EXIT for $NAME" >&2
    fi

    if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
        echo "[run_benchmark_energy] WARNING: no metrics for $NAME" >&2
        echo "$NAME,0,0,0,100,0,0,0,0,0,0,0,0" >> "$COMPARISON"
        stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
        sleep 2
        continue
    fi

    total="$(metrics_val total_tasks)"
    success="$(metrics_val success_count)"
    tput="$(metrics_val effective_throughput)"
    p25="$(metrics_val latency_p25_ms)"
    p50="$(metrics_val latency_p50_ms)"
    p75="$(metrics_val latency_p75_ms)"
    p95="$(metrics_val latency_p95_ms)"
    p99="$(metrics_val latency_p99_ms)"
    avg_lat="$(metrics_val latency_avg_ms)"

    goodput_pct="$(metrics_val goodput_pct)"
    slo_vio_pct="$(metrics_val slo_violation_pct)"
    if [[ -z "$goodput_pct" ]] && [[ "${total:-0}" -gt 0 ]]; then
        goodput_pct="$(awk "BEGIN{printf \"%.2f\", (${success:-0}/${total})*100}")"
        slo_vio_pct="$(awk "BEGIN{printf \"%.2f\", ((${total}-${success:-0})/${total})*100}")"
    fi

    avg_util="$(awk -F',' '/^\[WORKERS_BEGIN\]/{f=1;next} /^\[WORKERS_END\]/{f=0} f && $1!="worker_id" && NF>=4 {s+=$4; n++} END{if(n>0) printf "%.1f",s/n; else print "0.0"}' "$CLIENT_METRICS_FILE")"

    echo "$NAME,$total,${success:-0},${goodput_pct:-0},${slo_vio_pct:-100},\
$tput,$p25,$p50,$p75,$p95,$p99,$avg_lat,$avg_util" >> "$COMPARISON"

    echo "  -> goodput=${goodput_pct:-0}%  util=${avg_util}%  p99=${p99}ms"

    stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
    _CLEANUP_SERVER_PID=""
    _CLEANUP_WORKER_PIDS=()
    sleep 2
done

echo ""
echo "========================================================"
echo "  对比结果汇总"
echo "========================================================"
if command -v column &>/dev/null; then
    column -t -s ',' "$COMPARISON" || true
else
    cat "$COMPARISON"
fi
