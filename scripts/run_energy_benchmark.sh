#!/usr/bin/env bash
# scripts/run_energy_benchmark.sh
#
# 对 Poisson 和 MMPP trace 逐一回放，比较五种调度器的能耗指标。
# 每秒采样一次各 worker 的瞬时利用率，结合 config/power.csv 中的
# 设备功率参数，计算每个调度器在整段 trace 内的总能耗（焦耳）。
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/run_energy_benchmark.sh <worker_num> \
#       <device1> <count1> [<device2> <count2> ...] \
#       [run_num] [slo_ms]
#
# 示例：
#   ./scripts/run_energy_benchmark.sh 2 mlu100 3 mlu270 2
#   ./scripts/run_energy_benchmark.sh 2 mlu100 3 mlu270 2 3 250
#
# 可通过环境变量覆盖的可选参数：
#   RUN_NUM     (默认 1)
#   SLO_MS      (默认 250)
#   BUILD       (默认 ./build)
#   PORT        (默认 19901)
#   SERVER_IP   (默认 127.0.0.1)
#   PROFILER    (默认 config/profiler.csv)
#   POWER_CSV   (默认 config/power.csv)
#   IMAGE_PATH  (默认 /dev/null)
#   SLEEP_START (默认 2)
#   POISSON_ROOT (默认 inputs/generated_workloads/poisson)
#   MMPP_ROOT    (默认 inputs/generated_workloads/mmpp)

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
POISSON_ROOT="${POISSON_ROOT:-inputs/generated_workloads/poisson}"
MMPP_ROOT="${MMPP_ROOT:-inputs/generated_workloads/mmpp}"

# ---- 位置参数 ----
if [[ $# -lt 3 ]]; then
    sed -n '2,35p' "$0" | sed 's/^# \?//'
    echo ""
    echo "ERROR: 参数不足。需要 <worker_num> <device1> <count1> [...]" >&2
    exit 1
fi

WORKER_NUM="$1"; shift
REQUIRED=$(( WORKER_NUM * 2 ))
if [[ $# -lt $REQUIRED ]]; then
    echo "ERROR: worker_num=$WORKER_NUM 需要 $REQUIRED 个 device/count 参数，但只提供了 $# 个。" >&2
    exit 1
fi

WORKER_ARGS=()
DEVICE_NAMES=()
DEVICE_COUNTS=()
for ((i=0; i<WORKER_NUM; i++)); do
    WORKER_ARGS+=("$1" "$2")
    DEVICE_NAMES+=("$1")
    DEVICE_COUNTS+=("$2")
    shift 2
done

if [[ $# -ge 1 ]]; then RUN_NUM="${RUN_NUM:-$1}"; shift; else RUN_NUM="${RUN_NUM:-1}"; fi
if [[ $# -ge 1 ]]; then SLO_MS="${SLO_MS:-$1}"; shift; else SLO_MS="${SLO_MS:-250}"; fi

# ---- 检查二进制 ----
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_energy_benchmark] ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2
        exit 1
    fi
done

# ---- 检查 power.csv ----
if [[ ! -f "$POWER_CSV" ]]; then
    echo "[run_energy_benchmark] ERROR: $POWER_CSV not found." >&2
    exit 1
fi

# ---- 输出目录 ----
TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
OUTPUT_DIR="outputs/energy/${TIMESTAMP}"
mkdir -p "$OUTPUT_DIR"

RESULT_CSV="${OUTPUT_DIR}/energy_${TIMESTAMP}.csv"
echo "traffic_type,rate_label,csv_path,trace_seconds,csv_total_tasks,scheduler,\
total_tasks,success_count,goodput_pct,avg_utilization_pct,avg_power_W,energy_J" > "$RESULT_CSV"

echo ""
echo "================================================================"
echo "  Energy Benchmark (Poisson + MMPP)"
echo "  Power config : $POWER_CSV"
echo "  SLO          : ${SLO_MS}ms"
echo "  Runs/trace   : ${RUN_NUM}"
echo "  Output dir   : $OUTPUT_DIR"
echo "  Result CSV   : $RESULT_CSV"
echo "================================================================"

# ================================================================
# 辅助函数
# ================================================================

# 从 worker_id（格式 "<ip>::<device>:<idx>"）提取 device 类型
extract_device() {
    # e.g. "127.0.0.1::mlu100:0" -> "mlu100"
    echo "$1" | sed 's/.*::\([^:]*\):.*/\1/'
}

# 从 power.csv 读取指定设备的功率参数
# 输出：P_active_W P_idle_W（空格分隔）
get_power_params() {
    local device="$1"
    awk -F',' -v dev="$device" 'NR>1 && $1==dev {print $2, $3; exit}' "$POWER_CSV"
}

# 从 [ENERGY_SERIES_BEGIN]...[ENERGY_SERIES_END] 中计算能耗
# 参数：client_output_file  power_csv
# 输出：avg_power_W energy_J（空格分隔）
compute_energy() {
    local client_file="$1"
    local pcsv="$2"

    python3 - "$client_file" "$pcsv" <<'PYEOF'
import sys, csv, re, collections

client_file = sys.argv[1]
power_csv   = sys.argv[2]

# 读取功率参数表
power = {}
with open(power_csv) as f:
    for row in csv.DictReader(f):
        power[row['device_type']] = (float(row['P_active_W']), float(row['P_idle_W']))

# 解析 [ENERGY_SERIES_BEGIN]...[ENERGY_SERIES_END]
in_block = False
# {second -> {worker_id -> util_pct}}
series = collections.defaultdict(dict)
with open(client_file) as f:
    for line in f:
        line = line.rstrip('\n')
        if line == '[ENERGY_SERIES_BEGIN]':
            in_block = True
            continue
        if line == '[ENERGY_SERIES_END]':
            in_block = False
            continue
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

# 从 worker_id 提取 device 类型
def device_of(wid):
    m = re.match(r'.*::([^:]+):\d+', wid)
    return m.group(1) if m else ''

total_energy_J = 0.0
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
    total_energy_J  += instant_power * 1.0  # dt = 1s

avg_power_W = total_power_sum / n_seconds if n_seconds > 0 else 0.0
print(f"{avg_power_W:.3f} {total_energy_J:.3f}")
PYEOF
}

# ================================================================
# 主循环：依次处理 Poisson 和 MMPP
# ================================================================
declare -A TRAFFIC_ROOTS=( ["poisson"]="$POISSON_ROOT" ["mmpp"]="$MMPP_ROOT" )
declare -A TRAFFIC_METHODS=( ["poisson"]="4" ["mmpp"]="5" )

for traffic_type in poisson mmpp; do
    TRACE_ROOT="${TRAFFIC_ROOTS[$traffic_type]}"
    SEND_METHOD="${TRAFFIC_METHODS[$traffic_type]}"

    shopt -s nullglob
    csv_files=( "$TRACE_ROOT"/maf_peak30_*.csv )
    shopt -u nullglob

    if [[ ${#csv_files[@]} -eq 0 ]]; then
        echo "[run_energy_benchmark] WARNING: no CSV files under $TRACE_ROOT, skipping $traffic_type"
        continue
    fi

    TOTAL_FILES=${#csv_files[@]}
    FILE_IDX=0

    echo ""
    echo "================================================================"
    echo "  Traffic: $traffic_type  (send_method=$SEND_METHOD)"
    echo "  Trace root: $TRACE_ROOT  ($TOTAL_FILES files)"
    echo "================================================================"

    for csv_path in "${csv_files[@]}"; do
        FILE_IDX=$(( FILE_IDX + 1 ))
        rate_label="$(basename "$csv_path" .csv)"
        rate_label="${rate_label#maf_peak30_}"

        trace_seconds="$(awk 'NF {count++} END {print count+0}' "$csv_path")"
        csv_total_tasks="$(awk '{sum += $1} END {print sum+0}' "$csv_path")"

        echo ""
        echo "  [$FILE_IDX/$TOTAL_FILES] $traffic_type rate=$rate_label  seconds=$trace_seconds  tasks=$csv_total_tasks"

        # 多次运行，累计各调度器的指标
        declare -A acc_total acc_success acc_goodput acc_util acc_power acc_energy acc_count
        for sched in Clockwork Proteus Shepherd CocoServe; do
            acc_total[$sched]=0; acc_success[$sched]=0; acc_goodput[$sched]=0
            acc_util[$sched]=0;  acc_power[$sched]=0;  acc_energy[$sched]=0
            acc_count[$sched]=0
        done

        any_failed=false

        for run_idx in $(seq 1 "$RUN_NUM"); do
            echo "    --- Run $run_idx/$RUN_NUM ---"

            TMP_CMP="/tmp/cocoserve_energy_cmp_$$_${FILE_IDX}_${run_idx}.csv"
            TMP_CLIENT_BASE="/tmp/cocoserve_energy_client_$$_${FILE_IDX}_${run_idx}"

            set +e
            env BUILD="$BUILD" PORT="$PORT" SERVER_IP="$SERVER_IP" \
                PROFILER="$PROFILER" IMAGE_PATH="$IMAGE_PATH" \
                WORKLOAD_CSV="$csv_path" SLEEP_START="$SLEEP_START" \
                COMPARISON_OUT="$TMP_CMP" \
                CLIENT_LOG_PREFIX="$TMP_CLIENT_BASE" \
                bash "$SCRIPT_DIR/run_benchmark_energy.sh" \
                "$WORKER_NUM" "${WORKER_ARGS[@]}" \
                "$SLO_MS" "$trace_seconds" "$SEND_METHOD"
            bench_exit=$?
            set -e

            if [[ $bench_exit -ne 0 || ! -f "$TMP_CMP" ]]; then
                echo "    WARNING: run $run_idx failed for $csv_path" >&2
                any_failed=true
                break
            fi

            # 对每个调度器读取比较CSV并计算能耗
            while IFS=',' read -r sched total success goodput slovio tput p25 p50 p75 p95 p99 avg_lat avg_util; do
                [[ "$sched" == "scheduler" ]] && continue
                client_log="${TMP_CLIENT_BASE}_${sched}.txt"
                if [[ ! -f "$client_log" ]]; then
                    continue
                fi
                read -r avg_pw en_j < <(compute_energy "$client_log" "$POWER_CSV") \
                    || { avg_pw="0.000"; en_j="0.000"; }
                acc_total[$sched]=$(awk "BEGIN{print ${acc_total[$sched]}+$total}")
                acc_success[$sched]=$(awk "BEGIN{print ${acc_success[$sched]}+$success}")
                acc_goodput[$sched]=$(awk "BEGIN{print ${acc_goodput[$sched]}+$goodput}")
                acc_util[$sched]=$(awk "BEGIN{print ${acc_util[$sched]}+$avg_util}")
                acc_power[$sched]=$(awk "BEGIN{print ${acc_power[$sched]}+$avg_pw}")
                acc_energy[$sched]=$(awk "BEGIN{print ${acc_energy[$sched]}+$en_j}")
                acc_count[$sched]=$(( acc_count[$sched] + 1 ))
            done < "$TMP_CMP"

            rm -f "$TMP_CMP" "${TMP_CLIENT_BASE}"_*.txt
        done

        # 写入结果 CSV（取均值）
        for sched in Clockwork Proteus Shepherd CocoServe; do
            n="${acc_count[$sched]}"
            if [[ "$n" -eq 0 ]]; then
                echo "${traffic_type},${rate_label},${csv_path},${trace_seconds},${csv_total_tasks},${sched},0,0,0,0,0,0" >> "$RESULT_CSV"
                continue
            fi
            avg_total=$(awk "BEGIN{printf \"%.0f\", ${acc_total[$sched]}/$n}")
            avg_success=$(awk "BEGIN{printf \"%.0f\", ${acc_success[$sched]}/$n}")
            avg_goodput=$(awk "BEGIN{printf \"%.3f\", ${acc_goodput[$sched]}/$n}")
            avg_util=$(awk "BEGIN{printf \"%.2f\", ${acc_util[$sched]}/$n}")
            avg_power=$(awk "BEGIN{printf \"%.3f\", ${acc_power[$sched]}/$n}")
            avg_energy=$(awk "BEGIN{printf \"%.3f\", ${acc_energy[$sched]}/$n}")
            echo "${traffic_type},${rate_label},${csv_path},${trace_seconds},${csv_total_tasks},${sched},\
${avg_total},${avg_success},${avg_goodput},${avg_util},${avg_power},${avg_energy}" >> "$RESULT_CSV"
            echo "    $sched: energy=${avg_energy}J  avg_power=${avg_power}W  goodput=${avg_goodput}%"
        done

        unset acc_total acc_success acc_goodput acc_util acc_power acc_energy acc_count
        declare -A acc_total acc_success acc_goodput acc_util acc_power acc_energy acc_count
    done
done

echo ""
echo "================================================================"
echo "  能耗 benchmark 完成！结果写入: $RESULT_CSV"
echo "  共 $(awk 'NR>1' "$RESULT_CSV" | wc -l) 行数据"
echo "================================================================"
echo ""

# ================================================================
# 生成图表
# ================================================================
PYLIB="${PYLIB:-$(dirname "$SCRIPT_DIR")/.pylib/lib/python3.12/site-packages}"
if [[ -d "$PYLIB" ]]; then
    export PYTHONPATH="$PYLIB:${PYTHONPATH:-}"
fi

python3 "$SCRIPT_DIR/plot_energy.py" "$RESULT_CSV" "$OUTPUT_DIR"
