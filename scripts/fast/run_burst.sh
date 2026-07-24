#!/usr/bin/env bash
# scripts/fast/run_burst.sh
#
# 快速验证：Burst 发送模式（send_method=1）。
# 依次对四个调度器运行一次基准测试，结果写入 outputs/comparison_<TIMESTAMP>.csv。
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/fast/run_burst.sh <task_num> [worker_num device1 count1 [device2 count2 ...]]
#
# 示例：
#   ./scripts/fast/run_burst.sh 2000
#   ./scripts/fast/run_burst.sh 2000 2 mlu100 3 mlu270 2
#   ./scripts/fast/run_burst.sh 5000 1 mlu270 4
#
# 位置参数：
#   task_num    : 发送的任务总数（必填）
#   worker_num  : worker 设备组数量（可选，默认 2）
#   device# count#: 每组设备类型和数量（可选，默认 mlu100 3 mlu270 2）
#
# 可通过环境变量覆盖的可选参数：
#   SLO_MS      (默认 250)
#   BUILD       (默认 ./build)
#   PORT        (默认 19901)
#   SERVER_IP   (默认 127.0.0.1)
#   PROFILER    (默认 config/profiler.csv)
#   IMAGE_PATH  (默认 /dev/null)
#   SLEEP_START (默认 2)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/../.."

SLO_MS="${SLO_MS:-250}"
BUILD="${BUILD:-./build}"
PORT="${PORT:-19901}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-2}"

if [[ $# -lt 1 ]]; then
    sed -n '2,27p' "$0" | sed 's/^# \?//'
    echo ""
    echo "ERROR: 缺少 task_num 参数" >&2
    exit 1
fi

TASK_NUM="$1"; shift

# 解析可选的 worker 配置，默认为 2 mlu100 3 mlu270 2
if [[ $# -ge 1 ]]; then
    WORKER_NUM="$1"; shift
    WORKER_ARGS=()
    for ((i=0; i<WORKER_NUM; i++)); do
        if [[ $# -lt 2 ]]; then
            echo "ERROR: worker_num=$WORKER_NUM 需要 $((WORKER_NUM*2)) 个 device/count 参数" >&2
            exit 1
        fi
        WORKER_ARGS+=("$1" "$2")
        shift 2
    done
else
    WORKER_NUM=2
    WORKER_ARGS=(mlu100 3 mlu270 2)
fi

# 构造可读的设备信息
DEVICE_INFO=""
for ((i=0; i<WORKER_NUM; i++)); do
    [[ -n "$DEVICE_INFO" ]] && DEVICE_INFO+=", "
    DEVICE_INFO+="${WORKER_ARGS[$((i*2))]}×${WORKER_ARGS[$((i*2+1))]}"
done

echo "[run_burst] task_num=$TASK_NUM  slo=${SLO_MS}ms  workers=[$DEVICE_INFO]"

exec env \
    BUILD="$BUILD" \
    PORT="$PORT" \
    SERVER_IP="$SERVER_IP" \
    PROFILER="$PROFILER" \
    IMAGE_PATH="$IMAGE_PATH" \
    SLEEP_START="$SLEEP_START" \
    bash "$SCRIPT_DIR/../run_benchmark.sh" \
    "$WORKER_NUM" "${WORKER_ARGS[@]}" \
    "$SLO_MS" "$TASK_NUM" 1
