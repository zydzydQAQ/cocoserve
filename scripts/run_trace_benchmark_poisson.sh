#!/usr/bin/env bash
# scripts/run_trace_benchmark_poisson.sh
#
# 对 inputs/generated_workloads/poisson/ 下所有 maf_peak30_*.csv 逐一回放，
# 使用 send_method=2（trace-driven Poisson），比较四种调度器的性能指标。
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/run_trace_benchmark_poisson.sh <worker_num> \
#       <device1> <count1> [<device2> <count2> ...] \
#       [run_num] [slo_ms]
#
# 示例：
#   ./scripts/run_trace_benchmark_poisson.sh 1 mlu100 3
#   ./scripts/run_trace_benchmark_poisson.sh 2 mlu100 3 mlu270 2
#   ./scripts/run_trace_benchmark_poisson.sh 1 mlu100 3 3 500
#   ./scripts/run_trace_benchmark_poisson.sh 2 mlu100 3 mlu270 2 5 250
#
# 位置参数（worker 参数之后可追加）：
#   run_num  : 每个 trace 文件运行次数，结果取平均（默认 1）
#   slo_ms   : 请求 SLO 毫秒数（默认 250）
#
# 可通过环境变量覆盖的可选参数：
#   RUN_NUM     (默认 1)
#   SLO_MS      (默认 250)
#   BUILD       (默认 ./build)
#   PORT        (默认 19901)
#   SERVER_IP   (默认 127.0.0.1)
#   PROFILER    (默认 config/profiler.csv)
#   IMAGE_PATH  (默认 /dev/null)
#   SLEEP_START (默认 2)
#   TRACE_ROOT  (默认 inputs/generated_workloads/poisson)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

# ---- 可选环境变量 ----
BUILD="${BUILD:-./build}"
PORT="${PORT:-19901}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-2}"
TRACE_ROOT="${TRACE_ROOT:-inputs/generated_workloads/poisson}"

# ---- 位置参数：至少需要 worker_num + device/count 对 ----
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
for ((i=0; i<WORKER_NUM; i++)); do
    WORKER_ARGS+=("$1" "$2")
    shift 2
done

# ---- 解析可选的 run_num 和 slo_ms 位置参数 ----
if [[ $# -ge 1 ]]; then
    RUN_NUM="${RUN_NUM:-$1}"; shift
else
    RUN_NUM="${RUN_NUM:-1}"
fi
if [[ $# -ge 1 ]]; then
    SLO_MS="${SLO_MS:-$1}"; shift
else
    SLO_MS="${SLO_MS:-250}"
fi

# ---- 检查二进制 ----
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_trace_benchmark_poisson] ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2
        exit 1
    fi
done

# ---- 收集 CSV 文件 ----
shopt -s nullglob
csv_files=( "$TRACE_ROOT"/maf_peak30_*.csv )
shopt -u nullglob

if [[ ${#csv_files[@]} -eq 0 ]]; then
    echo "[run_trace_benchmark_poisson] ERROR: no CSV files found under $TRACE_ROOT" >&2
    exit 1
fi

OUTPUT_DIR="outputs/${SLO_MS}"
mkdir -p "$OUTPUT_DIR"

DATE_ONLY="$(date +%Y%m%d)"
TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
RESULT_CSV="${OUTPUT_DIR}/trace_poisson_${TIMESTAMP}.csv"

echo "rate_label,csv_path,trace_seconds,csv_total_tasks,scheduler,total_tasks,\
success_count,executed_count,executed_slo_miss_count,rejected_count,\
missing_count,goodput_pct,slo_violation_pct,throughput_rps,latency_p25_ms,\
latency_p50_ms,latency_p75_ms,latency_p95_ms,latency_p99_ms,\
latency_avg_ms,avg_utilization_pct" > "$RESULT_CSV"

append_failure_rows() {
    local rate_label="$1"
    local csv_path="$2"
    local trace_seconds="$3"
    local csv_total_tasks="$4"

    for scheduler in Clockwork Proteus Shepherd CocoServe; do
        echo "${rate_label},${csv_path},${trace_seconds},${csv_total_tasks},${scheduler},0,0,0,0,0,0,0,100,0,0,0,0,0,0,0,0" >> "$RESULT_CSV"
    done
}

echo ""
echo "================================================================"
echo "  Trace-driven Poisson Benchmark (send_method=2)"
echo "  Trace root : $TRACE_ROOT"
echo "  SLO        : ${SLO_MS}ms"
echo "  Runs/trace : ${RUN_NUM}"
echo "  Output dir : $OUTPUT_DIR"
echo "  Result CSV : $RESULT_CSV"
echo "================================================================"

TOTAL_FILES=${#csv_files[@]}
FILE_IDX=0

# Temp dir for per-run comparison files
TMP_AVG_DIR="/tmp/cocoserve_poisson_avg_$$"
mkdir -p "$TMP_AVG_DIR"
trap 'rm -rf "$TMP_AVG_DIR"; rm -f /tmp/cocoserve_poisson_cmp_$$_*.csv' EXIT

for csv_path in "${csv_files[@]}"; do
    FILE_IDX=$(( FILE_IDX + 1 ))

    rate_label="$(basename "$csv_path" .csv)"
    rate_label="${rate_label#maf_peak30_}"

    trace_seconds="$(awk 'NF {count++} END {print count+0}' "$csv_path")"
    csv_total_tasks="$(awk '{sum += $1} END {print sum+0}' "$csv_path")"

    echo ""
    echo "================================================================"
    echo "  [${FILE_IDX}/${TOTAL_FILES}] rate=${rate_label}  csv=$csv_path"
    echo "  trace_seconds=${trace_seconds}  csv_total_tasks=${csv_total_tasks}"
    echo "  Running ${RUN_NUM} time(s)..."
    echo "================================================================"

    run_comparison_files=()
    any_run_failed=false

    for run_idx in $(seq 1 "$RUN_NUM"); do
        echo ""
        echo "  --- Run ${run_idx}/${RUN_NUM} ---"

        TMP_CMP="/tmp/cocoserve_poisson_cmp_$$_${FILE_IDX}_${run_idx}.csv"

        set +e
        env BUILD="$BUILD" PORT="$PORT" SERVER_IP="$SERVER_IP" \
            PROFILER="$PROFILER" IMAGE_PATH="$IMAGE_PATH" \
            WORKLOAD_CSV="$csv_path" SLEEP_START="$SLEEP_START" \
            COMPARISON_OUT="$TMP_CMP" \
            bash "$SCRIPT_DIR/run_benchmark.sh" \
            "$WORKER_NUM" "${WORKER_ARGS[@]}" \
            "$SLO_MS" "$trace_seconds" 2
        benchmark_exit=$?
        set -e

        if [[ $benchmark_exit -ne 0 || ! -f "$TMP_CMP" ]]; then
            echo "[run_trace_benchmark_poisson] WARNING: run ${run_idx} failed for $csv_path" >&2
            any_run_failed=true
            break
        fi

        run_comparison_files+=("$TMP_CMP")
    done

    if [[ "$any_run_failed" == true || ${#run_comparison_files[@]} -eq 0 ]]; then
        echo "[run_trace_benchmark_poisson] WARNING: all/some runs failed for $csv_path, writing zeros" >&2
        append_failure_rows "$rate_label" "$csv_path" "$trace_seconds" "$csv_total_tasks"
        continue
    fi

    # ---- 对多次运行结果取平均，写入 RESULT_CSV ----
    # comparison CSV 列序：scheduler,total_tasks,success_count,goodput_pct,
    #   slo_violation_pct,throughput_rps,latency_p25_ms,latency_p50_ms,latency_p75_ms,
    #   latency_p95_ms,latency_p99_ms,latency_avg_ms,avg_utilization_pct
    awk -F',' -v OFS=',' \
        -v rate_label="$rate_label" \
        -v csv_path="$csv_path" \
        -v trace_seconds="$trace_seconds" \
        -v csv_total_tasks="$csv_total_tasks" \
        -v n="${#run_comparison_files[@]}" '
        NR==1 { next }  # skip header of each file
        NF > 0 {
            sched = $1
            sum_total[sched]   += $2
            sum_success[sched] += $3
            sum_executed[sched]  += $4
            sum_exec_miss[sched] += $5
            sum_rejected[sched]  += $6
            sum_missing[sched]   += $7
            sum_goodput[sched]   += $8
            sum_slovio[sched]    += $9
            sum_tput[sched]      += $10
            sum_p25[sched]       += $11
            sum_p50[sched]       += $12
            sum_p75[sched]       += $13
            sum_p95[sched]       += $14
            sum_p99[sched]       += $15
            sum_avg_lat[sched]   += $16
            sum_util[sched]      += $17
            count[sched]++
        }
        END {
            order[1]="Clockwork"; order[2]="Proteus"
            order[3]="Shepherd";  order[4]="CocoServe"
            for (i=1; i<=4; i++) {
                s = order[i]
                c = (count[s] > 0) ? count[s] : 1
                printf "%s,%s,%s,%s,%s,%.3f,%.0f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.1f\n",
                    rate_label, csv_path, trace_seconds, csv_total_tasks, s,
                    sum_total[s]/c, sum_success[s]/c,
                    sum_executed[s]/c, sum_exec_miss[s]/c,
                    sum_rejected[s]/c, sum_missing[s]/c,
                    sum_goodput[s]/c, sum_slovio[s]/c,
                    sum_tput[s]/c,
                    sum_p25[s]/c, sum_p50[s]/c, sum_p75[s]/c,
                    sum_p95[s]/c, sum_p99[s]/c,
                    sum_avg_lat[s]/c, sum_util[s]/c
            }
        }
    ' "${run_comparison_files[@]}" >> "$RESULT_CSV"
done

echo ""
echo "================================================================"
echo "  Poisson trace benchmark 完成！结果写入: $RESULT_CSV"
echo "  共 $(awk 'NR>1' "$RESULT_CSV" | wc -l) 行数据"
echo "================================================================"

# ================================================================
# 生成额外的对比 CSV
# ================================================================

# ---- CSV A: task_num vs success_count ----
CSV_A="${OUTPUT_DIR}/comparison_${DATE_ONLY}_tasknum_vs_successcount.csv"
{ echo "task_num,Clockwork_success_count,Proteus_success_count,Shepherd_success_count,CocoServe_success_count"
  awk -F',' '
    NR==1 { next }
    NF > 0 {
        key = $4; sched = $5
        data[key SUBSEP sched] = $7
        keys[key] = 1
    }
    END {
        for (k in keys)
            printf "%s,%.0f,%.0f,%.0f,%.0f\n", k,
                data[k SUBSEP "Clockwork"]+0, data[k SUBSEP "Proteus"]+0,
                data[k SUBSEP "Shepherd"]+0,  data[k SUBSEP "CocoServe"]+0
    }
  ' "$RESULT_CSV" | sort -t',' -k1,1n
} > "$CSV_A"
echo "  task_num vs success_count: $CSV_A"

# ---- CSV B: task_num vs utilization ----
CSV_B="${OUTPUT_DIR}/comparison_${DATE_ONLY}_tasknum_vs_utilization.csv"
{ echo "task_num,Clockwork_utilization_pct,Proteus_utilization_pct,Shepherd_utilization_pct,CocoServe_utilization_pct"
  awk -F',' '
    NR==1 { next }
    NF > 0 {
        key = $4; sched = $5
        data[key SUBSEP sched] = $21
        keys[key] = 1
    }
    END {
        for (k in keys)
            printf "%s,%.1f,%.1f,%.1f,%.1f\n", k,
                data[k SUBSEP "Clockwork"]+0, data[k SUBSEP "Proteus"]+0,
                data[k SUBSEP "Shepherd"]+0,  data[k SUBSEP "CocoServe"]+0
    }
  ' "$RESULT_CSV" | sort -t',' -k1,1n
} > "$CSV_B"
echo "  task_num vs utilization  : $CSV_B"

# ---- CSV C: latency CDF comparison (averaged across all rate_labels) ----
# Rows: percentile point; Columns: per-scheduler latency at that percentile
CSV_C="${OUTPUT_DIR}/comparison_${DATE_ONLY}_latency_vs_cdf.csv"
awk -F',' '
    NR==1 { next }
    NF > 0 {
        sched = $5
        sum_p25[sched]  += $15  # latency_p25_ms
        sum_p50[sched]  += $16  # latency_p50_ms
        sum_p75[sched]  += $17  # latency_p75_ms
        sum_p95[sched]  += $18  # latency_p95_ms
        sum_p99[sched]  += $19  # latency_p99_ms
        cnt[sched]++
    }
    END {
        scheds[1]="Clockwork"; scheds[2]="Proteus"
        scheds[3]="Shepherd";  scheds[4]="CocoServe"
        # Print header
        printf "percentile_pct"
        for (i=1; i<=4; i++) printf ",%s_latency_ms", scheds[i]
        printf "\n"
        # Each row is one percentile level
        split("25 50 75 95 99", pcts, " ")
        for (pi=1; pi<=5; pi++) {
            pct = pcts[pi]
            printf "%s", pct
            for (i=1; i<=4; i++) {
                s = scheds[i]
                c = (cnt[s] > 0) ? cnt[s] : 1
                if      (pct == "25") val = sum_p25[s]/c
                else if (pct == "50") val = sum_p50[s]/c
                else if (pct == "75") val = sum_p75[s]/c
                else if (pct == "95") val = sum_p95[s]/c
                else                  val = sum_p99[s]/c
                printf ",%.3f", val
            }
            printf "\n"
        }
    }
' "$RESULT_CSV" > "$CSV_C"
echo "  latency CDF comparison   : $CSV_C"

echo ""

# ---- 打印汇总：每个 rate_label 下 CocoServe vs Shepherd goodput 对比 ----
echo "=== 汇总：CocoServe vs Shepherd goodput_pct ==="
echo ""
printf "%-10s %-12s %-12s %-10s\n" "rate" "CocoServe%" "Shepherd%" "Delta"
awk -F',' '
    NR==1 { next }
    $5=="CocoServe" { key=$1; coco[key]=$12 }
    $5=="Shepherd"  { key=$1; shep[key]=$12 }
    END {
        for (k in shep) {
            c = coco[k]+0; s = shep[k]+0
            printf "%-10s %-12.2f %-12.2f %-10.2f\n", k, c, s, c-s
        }
    }
' "$RESULT_CSV" | sort
