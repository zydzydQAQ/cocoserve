#!/usr/bin/env bash
# scripts/run_ilp_benchmark.sh
#
# 仅对三种 CocoServe ILP 变体运行单次性能对比，输出 comparison CSV。
# 供 run_trace_ilp_comparison_poisson.sh 调用，也可独立使用。
#
# ILP 变体:
#   type  4 = CocoServe-DistILP         (原始 Distance ILP)
#   type  9 = CocoServe-HerdILP         (HERD ILP)
#   type 10 = CocoServe-DistUrgencyILP  (Distance ILP + urgency 加权，实验性)
#
# 用法（与 run_benchmark.sh 相同）：
#   cd /path/to/cocoserve
#   ./scripts/run_ilp_benchmark.sh <worker_num> \
#       <device1> <count1> [<device2> <count2> ...] \
#       <slo_ms> <task_num> <send_method>
#
# 可通过环境变量覆盖的可选参数：
#   PORT           (默认 19901)
#   SERVER_IP      (默认 127.0.0.1)
#   PROFILER       (默认 config/profiler.csv)
#   IMAGE_PATH     (默认 /dev/null)
#   BUILD          (默认 ./build)
#   WORKLOAD_CSV   (默认 inputs/workload_sample.csv)
#   SLEEP_START    (默认 2)
#   COMPARISON_DIR (默认 outputs/<slo_ms>)  — comparison CSV 写入目录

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

if [[ $# -lt 4 ]]; then
    sed -n '2,32p' "$0" | sed 's/^# \?//'
    echo ""
    echo "ERROR: 参数不足" >&2
    exit 1
fi

WORKER_NUM="$1"; shift

REQUIRED=$(( WORKER_NUM * 2 + 3 ))
if [[ $# -lt $REQUIRED ]]; then
    echo "ERROR: worker_num=$WORKER_NUM 需要 $((WORKER_NUM*2)) 个 device/count 参数 + slo_ms task_num send_method，共 $REQUIRED 个，但只提供了 $# 个。" >&2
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

# ---- ILP 变体 ID → 名称映射 ----
declare -A SCHED_NAME
SCHED_NAME[4]="CocoServe-DistILP"
SCHED_NAME[9]="CocoServe-HerdILP"
SCHED_NAME[10]="CocoServe-DistUrgencyILP"

# ---- 检查二进制是否存在 ----
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_ilp_benchmark] ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2
        exit 1
    fi
done

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
COMPARISON="${COMPARISON_OUT:-/tmp/cocoserve_ilp_comparison_${TIMESTAMP}_$$.csv}"
mkdir -p "$(dirname "$COMPARISON")"

# ---- 写 CSV 表头 ----
echo "scheduler,total_tasks,success_count,goodput_pct,slo_violation_pct,\
throughput_rps,latency_p25_ms,latency_p50_ms,latency_p75_ms,latency_p95_ms,\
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

# ---- 解析 client 输出中某个 metric 的值 ----
metrics_val() {
    awk -F',' -v key="$1" '$1==key{print $2}' "$CLIENT_METRICS_FILE" | tr -d '[:space:]'
}

# ---- 打印设备组信息 ----
device_info() {
    local parts=()
    for ((i=0; i<WORKER_NUM; i++)); do
        parts+=("${DEVICE_NAMES[$i]}×${DEVICE_COUNTS[$i]}")
    done
    local IFS=', '
    echo "${parts[*]}"
}

# ---- 依次运行三个 ILP 变体 ----
for ID in 4 9 10; do
    NAME="${SCHED_NAME[$ID]}"

    echo ""
    echo "========================================================"
    echo "  Scheduler : $NAME  (type=$ID)"
    echo "  Devices   : $(device_info)"
    echo "  Tasks=$TASK_NUM  SLO=${SLO_MS}ms  SendMethod=$SEND_METHOD"
    echo "========================================================"

    "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
    SERVER_PID=$!
    sleep "$SLEEP_START"

    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "[run_ilp_benchmark] ERROR: server_main failed to start for scheduler $NAME" >&2
        echo "$NAME,0,0,0,100,0,0,0,0,0,0,0,0" >> "$COMPARISON"
        continue
    fi

    WORKER_PIDS=()
    for ((i=0; i<WORKER_NUM; i++)); do
        "$BUILD/worker_main" "$SERVER_IP" "$PORT" \
            "${DEVICE_NAMES[$i]}" "${DEVICE_COUNTS[$i]}" "$PROFILER" &
        WORKER_PIDS+=($!)
    done
    sleep "$SLEEP_START"

    CLIENT_METRICS_FILE="/tmp/cocoserve_ilp_client_$$.txt"
    set +e
    "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
        "$SLO_MS" "$TASK_NUM" "$SEND_METHOD" "$WORKLOAD_CSV" \
        2>&1 | tee "$CLIENT_METRICS_FILE"
    CLIENT_EXIT=${PIPESTATUS[0]}
    set -e

    if [[ $CLIENT_EXIT -ne 0 ]]; then
        echo "[run_ilp_benchmark] WARNING: client_main exited with code $CLIENT_EXIT" >&2
    fi

    if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
        echo "[run_ilp_benchmark] WARNING: no metrics detected for $NAME" >&2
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
    sleep 2
done

echo ""
echo "========================================================"
echo "  ILP 对比结果汇总如下"
echo "========================================================"
echo ""
if command -v column &>/dev/null; then
    column -t -s ',' "$COMPARISON"
else
    cat "$COMPARISON"
fi
