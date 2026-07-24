#!/usr/bin/env bash
# scripts/run_multi_benchmark.sh
#
# 多场景批量 benchmark：对 SLO / 任务数 / 发送方式 三个维度进行循环测试。
#
# 用法：
#   ./scripts/run_multi_benchmark.sh <worker_num> \
#       <device1> <count1> [<device2> <count2> ...] \
#       <slo_start> <slo_end> <slo_step> \
#       <task_start> <task_end> <task_step> \
#       <method_start> <method_end> <method_step>
#
# 示例：
#   ./scripts/run_multi_benchmark.sh 2 mlu100 3 mlu270 2 200 500 100 1000 5000 2000 1 2 1
#
# 位置参数：
#   worker_num          : 设备组数量
#   device# count#      : 设备名称 及 worker 数量（重复 worker_num 次）
#   slo_start/end/step  : SLO 范围（毫秒），step 为正整数
#   task_start/end/step : 任务总数范围
#   method_start/end/step: 发送方式范围（1=burst, 2=MAF2021, 3=MAF2019）
#
# 可选环境变量（同 run_benchmark.sh）：
#   PORT, SERVER_IP, PROFILER, IMAGE_PATH, BUILD, WORKLOAD_CSV, SLEEP_START

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

BUILD="${BUILD:-./build}"

# ---- 参数不足时打印帮助 ----
if [[ $# -lt 13 ]]; then
    sed -n '2,30p' "$0" | sed 's/^# \?//'
    echo "ERROR: 参数不足，至少需要 worker_num + (device/count)×worker_num + 9 个范围参数。" >&2
    exit 1
fi

# ---- 解析 worker config（与 run_benchmark.sh 相同） ----
WORKER_NUM="$1"; shift

REQUIRED_MIN=$(( WORKER_NUM * 2 + 9 ))
if [[ $# -lt $REQUIRED_MIN ]]; then
    echo "ERROR: worker_num=$WORKER_NUM 需要 $((WORKER_NUM*2)) 个 device/count 参数，" \
         "再加 9 个范围参数，共 $REQUIRED_MIN 个，但只提供了 $# 个。" >&2
    exit 1
fi

DEVICE_NAMES=()
DEVICE_COUNTS=()
for ((i=0; i<WORKER_NUM; i++)); do
    DEVICE_NAMES+=("$1")
    DEVICE_COUNTS+=("$2")
    shift 2
done

# ---- 解析三组范围参数 ----
SLO_START="$1";    SLO_END="$2";    SLO_STEP="$3";    shift 3
TASK_START="$1";   TASK_END="$2";   TASK_STEP="$3";   shift 3
METHOD_START="$1"; METHOD_END="$2"; METHOD_STEP="$3"; shift 3

# ---- 检查二进制 ----
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2
        exit 1
    fi
done

mkdir -p outputs

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
MASTER_CSV="outputs/multi_comparison_${TIMESTAMP}.csv"

# ---- 写 Master CSV 表头（多两列：slo_ms, send_method） ----
echo "slo_ms,task_num,send_method,scheduler,total_tasks,success_count,\
executed_count,executed_slo_miss_count,rejected_count,missing_count,\
goodput_pct,slo_violation_pct,throughput_rps,latency_p25_ms,latency_p50_ms,\
latency_p75_ms,latency_p95_ms,latency_p99_ms,latency_avg_ms,\
avg_utilization_pct" > "$MASTER_CSV"

# ---- 构建 worker 参数字符串（传给 run_benchmark.sh） ----
WORKER_ARGS=()
for ((i=0; i<WORKER_NUM; i++)); do
    WORKER_ARGS+=("${DEVICE_NAMES[$i]}" "${DEVICE_COUNTS[$i]}")
done

TOTAL_CASES=0
PASS_CASES=0

echo ""
echo "================================================================"
echo "  Multi-Benchmark: slo=[${SLO_START}..${SLO_END} step ${SLO_STEP}]"
echo "                   tasks=[${TASK_START}..${TASK_END} step ${TASK_STEP}]"
echo "                   method=[${METHOD_START}..${METHOD_END} step ${METHOD_STEP}]"
echo "================================================================"

for (( SLO=SLO_START; SLO<=SLO_END; SLO+=SLO_STEP )); do
  for (( TASKS=TASK_START; TASKS<=TASK_END; TASKS+=TASK_STEP )); do
    for (( METHOD=METHOD_START; METHOD<=METHOD_END; METHOD+=METHOD_STEP )); do

        TOTAL_CASES=$(( TOTAL_CASES + 1 ))
        echo ""
        echo "---- Case #${TOTAL_CASES}: SLO=${SLO}ms  tasks=${TASKS}  method=${METHOD} ----"

        TMP_CMP="/tmp/cocoserve_multi_${TOTAL_CASES}_$$.csv"

        # 调用 run_benchmark.sh（set -e 暂停以允许 run_benchmark 内部失败不终止此脚本）
        set +e
        COMPARISON_OUT="$TMP_CMP" bash "$SCRIPT_DIR/run_benchmark.sh" \
            "$WORKER_NUM" "${WORKER_ARGS[@]}" \
            "$SLO" "$TASKS" "$METHOD"
        RUN_EXIT=$?
        set -e

        if [[ $RUN_EXIT -ne 0 || ! -f "$TMP_CMP" ]]; then
            echo "WARNING: run_benchmark.sh exited with code $RUN_EXIT for SLO=$SLO tasks=$TASKS method=$METHOD" >&2
            rm -f "$TMP_CMP"
            continue
        fi

        # 将 comparison CSV 中的每个数据行加上 slo_ms/task_num/send_method 前缀，追加到 master CSV
        # 跳过表头行
        tail -n +2 "$TMP_CMP" | while IFS= read -r line; do
            [[ -z "$line" ]] && continue
            echo "${SLO},${TASKS},${METHOD},${line}" >> "$MASTER_CSV"
        done

        # 检查本场景 CocoServe vs Shepherd
        COCO_GP="$(grep '^CocoServe,' "$TMP_CMP" | cut -d',' -f8 | head -1)"
        SHEP_GP="$(grep '^Shepherd,'  "$TMP_CMP" | cut -d',' -f8 | head -1)"
        if [[ -n "$COCO_GP" && -n "$SHEP_GP" ]]; then
            DIFF="$(awk "BEGIN{printf \"%.2f\", ${COCO_GP} - ${SHEP_GP}}")"
            WIN="LOSE"
            if awk "BEGIN{exit !($COCO_GP > $SHEP_GP)}"; then
                WIN="WIN ✓"; PASS_CASES=$(( PASS_CASES + 1 ))
            fi
            echo "  CocoServe=${COCO_GP}%  Shepherd=${SHEP_GP}%  Δ=${DIFF}%  [${WIN}]"
        fi

        rm -f "$TMP_CMP"

    done
  done
done

echo ""
echo "================================================================"
echo "  全部场景完成: ${PASS_CASES}/${TOTAL_CASES} 场景 CocoServe > Shepherd"
echo "  汇总结果写入: ${MASTER_CSV}"
echo "================================================================"
echo ""

# ---- 打印 Master 汇总表（按 send_method 分组） ----
echo "=== Master 汇总（CocoServe vs Shepherd goodput_pct, Δ） ==="
echo ""

for (( M=METHOD_START; M<=METHOD_END; M+=METHOD_STEP )); do
    case "$M" in
        1) MNAME="Burst" ;;
        2) MNAME="MAF2021" ;;
        3) MNAME="MAF2019" ;;
        *) MNAME="Method${M}" ;;
    esac
    echo "--- send_method=${M} (${MNAME}) ---"
    printf "%-10s %-10s %-12s %-12s %-8s\n" "slo_ms" "task_num" "CocoServe%" "Shepherd%" "Delta%"
    grep "^[0-9]*,[0-9]*,${M}," "$MASTER_CSV" | while IFS=',' read -r slo tasks method sched total succ gp rest; do
        : # handled below via awk for pairing
    done
    # Pair CocoServe and Shepherd rows via awk
    awk -F',' -v m="$M" '
        NR==1 { next }
        $3==m && $4=="CocoServe" { key=$1","$2; coco[key]=$11 }
        $3==m && $4=="Shepherd"  { key=$1","$2; shep[key]=$11 }
        END {
            for (k in coco) {
                split(k, a, ",")
                slo=a[1]; tasks=a[2]
                c=coco[k]+0; s=shep[k]+0
                diff=c-s
                printf "%-10s %-10s %-12.2f %-12.2f %-8.2f\n", slo, tasks, c, s, diff
            }
        }
    ' "$MASTER_CSV" | sort -n -k1 -k2
    echo ""
done
