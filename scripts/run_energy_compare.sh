#!/usr/bin/env bash
# scripts/run_energy_compare.sh
#
# 统一测试四个调度器的能耗，输出仅含能耗的精简 CSV 及归一化表格。
# 使用 send_method=4（Poisson+retry）或 5（MMPP+retry），所有任务保证完成。
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/run_energy_compare.sh <worker_num> \
#       <device1> <count1> [<device2> <count2> ...] \
#       <slo_ms> <send_method> <workload_csv>
#
# 示例：
#   ./scripts/run_energy_compare.sh 1 mlu270 4 250 4 \
#       inputs/generated_workloads/poisson/maf_peak30_4k.csv
#
#   ./scripts/run_energy_compare.sh 2 mlu100 3 mlu270 2 300 5 \
#       inputs/generated_workloads/mmpp/maf_peak30_8k.csv
#
# 可选环境变量：
#   BUILD       (默认 ./build)
#   PORT        (默认 19901)
#   SERVER_IP   (默认 127.0.0.1)
#   PROFILER    (默认 config/profiler.csv)
#   POWER_CSV   (默认 config/power.csv)
#   IMAGE_PATH  (默认 /dev/null)
#   SLEEP_START (默认 2)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

# ---- 可选环境变量 ----
BUILD="${BUILD:-./build}"
PORT="${PORT:-19901}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
POWER_CSV="${POWER_CSV:-config/power.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-2}"

# ---- 参数解析 ----
usage() {
    sed -n '2,35p' "$0" | sed 's/^# \?//'
    echo ""
    echo "ERROR: $*" >&2
    exit 1
}

[[ $# -lt 5 ]] && usage "参数不足"

WORKER_NUM="$1"; shift
REQUIRED=$(( WORKER_NUM * 2 + 3 ))
[[ $# -lt $REQUIRED ]] && usage "worker_num=$WORKER_NUM 需要 $REQUIRED 个参数，但只提供了 $#"

DEVICE_NAMES=()
DEVICE_COUNTS=()
for ((i=0; i<WORKER_NUM; i++)); do
    DEVICE_NAMES+=("$1")
    DEVICE_COUNTS+=("$2")
    shift 2
done

SLO_MS="$1"
SEND_METHOD="$2"
WORKLOAD_CSV="$3"

[[ "$SEND_METHOD" != "4" && "$SEND_METHOD" != "5" ]] && \
    usage "send_method 必须为 4（Poisson+retry）或 5（MMPP+retry），当前：$SEND_METHOD"
[[ ! -f "$WORKLOAD_CSV" ]] && usage "找不到 workload_csv: $WORKLOAD_CSV"

# trace 秒数 = CSV 行数
TASK_NUM="$(awk 'NF{c++} END{print c+0}' "$WORKLOAD_CSV")"

# ---- 检查二进制 ----
for BIN in server_main worker_main client_main; do
    [[ ! -x "$BUILD/$BIN" ]] && \
        { echo "[run_energy_compare] ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2; exit 1; }
done

[[ ! -f "$POWER_CSV" ]] && \
    { echo "[run_energy_compare] ERROR: $POWER_CSV not found." >&2; exit 1; }

# ---- 输出目录 ----
TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
OUTPUT_DIR="outputs/energy_compare/${TIMESTAMP}"
mkdir -p "$OUTPUT_DIR"

RESULT_CSV="${OUTPUT_DIR}/energy_compare_${TIMESTAMP}.csv"
echo "scheduler,total_tasks,success_count,energy_J,energy_per_req_J,normalized_epr" > "$RESULT_CSV"

TRAFFIC_LABEL="$(basename "$WORKLOAD_CSV" .csv)"

echo ""
echo "================================================================"
echo "  Energy Compare (4 schedulers)"
echo "  Workload   : $WORKLOAD_CSV  ($TASK_NUM seconds)"
echo "  SLO        : ${SLO_MS}ms"
echo "  SendMethod : $SEND_METHOD  (4=Poisson+retry, 5=MMPP+retry)"
echo "  Power cfg  : $POWER_CSV"
echo "  Output dir : $OUTPUT_DIR"
echo "================================================================"

# ================================================================
# 辅助函数
# ================================================================

kill_port() {
    local port="$1"
    if command -v fuser &>/dev/null; then
        fuser -k "${port}/tcp" 2>/dev/null || true
    fi
    pkill -9 -f "server_main $port"  2>/dev/null || true
    pkill -9 -f "worker_main.*$port" 2>/dev/null || true
    sleep 2
}

stop_processes() {
    local server_pid="$1"; shift
    kill "$server_pid" 2>/dev/null || true
    for pid in "$@"; do kill "$pid" 2>/dev/null || true; done
    wait "$server_pid" 2>/dev/null || true
    for pid in "$@"; do wait "$pid" 2>/dev/null || true; done
}

_CLEANUP_SERVER_PID=""
_CLEANUP_WORKER_PIDS=()
_cleanup_signal() {
    trap - INT TERM
    set +e
    [[ -n "$_CLEANUP_SERVER_PID" ]] && kill "$_CLEANUP_SERVER_PID" 2>/dev/null
    local _pid
    for _pid in "${_CLEANUP_WORKER_PIDS[@]}"; do kill "$_pid" 2>/dev/null; done
    kill_port "$PORT"
    exit 130
}
trap '_cleanup_signal' INT TERM

# 从 [ENERGY_SERIES_BEGIN]...[ENERGY_SERIES_END] 计算能耗
# 输出：avg_power_W energy_J（空格分隔）
compute_energy() {
    local client_file="$1"
    local pcsv="$2"

    python3 - "$client_file" "$pcsv" <<'PYEOF'
import sys, csv, re, collections

client_file = sys.argv[1]
power_csv   = sys.argv[2]

power = {}
with open(power_csv) as f:
    for row in csv.DictReader(f):
        power[row['device_type']] = (float(row['P_active_W']), float(row['P_idle_W']))

in_block = False
series = collections.defaultdict(dict)
with open(client_file) as f:
    for line in f:
        line = line.rstrip('\n')
        if line == '[ENERGY_SERIES_BEGIN]':
            in_block = True; continue
        if line == '[ENERGY_SERIES_END]':
            in_block = False; continue
        if not in_block or line.startswith('second,'):
            continue
        parts = line.split(',')
        if len(parts) < 3:
            continue
        sec      = int(parts[0])
        wid      = parts[1]
        util_pct = float(parts[2])
        series[sec][wid] = util_pct

if not series:
    print("0.0 0.0")
    sys.exit(0)

def device_of(wid):
    m = re.match(r'.*::([^:]+):\d+', wid)
    return m.group(1) if m else ''

total_energy_J  = 0.0
total_power_sum = 0.0
n_seconds = len(series)

for sec in sorted(series):
    instant_power = 0.0
    for wid, util_pct in series[sec].items():
        dev = device_of(wid)
        if dev not in power:
            continue
        p_active, p_idle = power[dev]
        util = util_pct / 100.0
        instant_power += util * p_active + (1.0 - util) * p_idle
    total_power_sum += instant_power
    total_energy_J  += instant_power * 1.0

avg_power_W = total_power_sum / n_seconds if n_seconds > 0 else 0.0
print(f"{avg_power_W:.3f} {total_energy_J:.3f}")
PYEOF
}

metrics_val() {
    awk -F',' -v key="$1" '$1==key{print $2}' "$CLIENT_LOG" | tr -d '[:space:]'
}

# ================================================================
# 主循环：依次测四个调度器
# ================================================================
declare -A SCHED_NAME=( [1]="Clockwork" [2]="Proteus" [3]="Shepherd" [4]="CocoServe" )

for ID in 1 2 3 4; do
    NAME="${SCHED_NAME[$ID]}"

    echo ""
    echo "------------------------------------------------------------"
    echo "  Scheduler: $NAME  (type=$ID)"
    echo "------------------------------------------------------------"

    kill_port "$PORT"

    "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
    SERVER_PID=$!
    _CLEANUP_SERVER_PID=$SERVER_PID
    _CLEANUP_WORKER_PIDS=()
    sleep "$SLEEP_START"

    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "  ERROR: server_main failed for $NAME" >&2
        echo "$NAME,0,0,0.0,0.0,0.0" >> "$RESULT_CSV"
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

    CLIENT_LOG="${OUTPUT_DIR}/client_log_${NAME}.txt"

    set +e
    "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
        "$SLO_MS" "$TASK_NUM" "$SEND_METHOD" "$WORKLOAD_CSV" \
        2>&1 | tee "$CLIENT_LOG"
    CLIENT_EXIT=${PIPESTATUS[0]}
    set -e

    [[ $CLIENT_EXIT -ne 0 ]] && \
        echo "  WARNING: client_main exited $CLIENT_EXIT for $NAME" >&2

    if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_LOG" 2>/dev/null; then
        echo "  WARNING: no metrics for $NAME" >&2
        echo "$NAME,0,0,0.0,0.0,0.0" >> "$RESULT_CSV"
        stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
        sleep 2
        continue
    fi

    total="$(metrics_val total_tasks)"
    success="$(metrics_val success_count)"

    read -r _avg_pw energy_j < <(compute_energy "$CLIENT_LOG" "$POWER_CSV") \
        || { _avg_pw="0.000"; energy_j="0.000"; }

    energy_per_req="$(awk "BEGIN{
        s=${success:-0}; e=${energy_j:-0}
        printf \"%.4f\", (s>0 ? e/s : 0)
    }")"

    # normalized_epr placeholder — filled after all schedulers run
    echo "$NAME,${total:-0},${success:-0},${energy_j},${energy_per_req},placeholder" >> "$RESULT_CSV"

    echo "  -> success=${success:-0}/${total:-0}  energy=${energy_j}J  per_req=${energy_per_req}J"

    stop_processes "$SERVER_PID" "${WORKER_PIDS[@]}"
    _CLEANUP_SERVER_PID=""
    _CLEANUP_WORKER_PIDS=()
    sleep 2
done

# ================================================================
# 归一化：用 Python 替换 placeholder，打印汇总表
# ================================================================
python3 - "$RESULT_CSV" <<'PYEOF'
import sys, csv, os

path = sys.argv[1]
rows = list(csv.DictReader(open(path)))

# 找 CocoServe 基准
baseline = None
for r in rows:
    if r['scheduler'] == 'CocoServe':
        v = float(r['energy_per_req_J'])
        if v > 0:
            baseline = v
        break

# 计算归一化并重写 CSV
header = ['scheduler','total_tasks','success_count','energy_J','energy_per_req_J','normalized_epr']
out = []
for r in rows:
    epr = float(r['energy_per_req_J'])
    norm = (epr / baseline) if (baseline and baseline > 0) else float('nan')
    r['normalized_epr'] = f"{norm:.4f}" if not (norm != norm) else "nan"
    out.append(r)

with open(path, 'w', newline='') as f:
    w = csv.DictWriter(f, fieldnames=header)
    w.writeheader()
    w.writerows(out)

# 终端汇总表
print()
print("=" * 65)
print("  Energy Comparison (normalized to CocoServe = 1.0)")
print("=" * 65)
print(f"  {'Scheduler':<14} {'total':>6} {'success':>7} {'energy_J':>10} {'per_req_J':>10} {'normalized':>10}")
print("  " + "-" * 62)
for r in out:
    print(f"  {r['scheduler']:<14} {r['total_tasks']:>6} {r['success_count']:>7} "
          f"{float(r['energy_J']):>10.3f} {float(r['energy_per_req_J']):>10.4f} "
          f"{r['normalized_epr']:>10}")
print("=" * 65)
print(f"  Output: {path}")
print()
PYEOF

