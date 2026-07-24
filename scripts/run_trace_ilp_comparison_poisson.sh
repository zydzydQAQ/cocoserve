#!/usr/bin/env bash
# scripts/run_trace_ilp_comparison_poisson.sh
#
# 对三种 CocoServe ILP 变体（DistILP / HerdILP / DistUrgencyILP）进行
# Poisson trace 驱动的性能对比，支持多次重复取平均。
# 完成后自动生成 ilp_diff.md，包含实验配置、数据表格与分析结论。
#
# ILP 变体:
#   type  4 = CocoServe-DistILP         (原始 Distance ILP)
#   type  9 = CocoServe-HerdILP         (HERD ILP)
#   type 10 = CocoServe-DistUrgencyILP  (Distance ILP + urgency 加权，实验性)
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/run_trace_ilp_comparison_poisson.sh <worker_num> \
#       <device1> <count1> [<device2> <count2> ...] \
#       [run_num] [slo_ms]
#
# 示例：
#   ./scripts/run_trace_ilp_comparison_poisson.sh 1 mlu100 3
#   ./scripts/run_trace_ilp_comparison_poisson.sh 2 mlu100 3 mlu270 2 3 250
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

BUILD="${BUILD:-./build}"
PORT="${PORT:-19901}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-2}"
TRACE_ROOT="${TRACE_ROOT:-inputs/generated_workloads/poisson}"

if [[ $# -lt 3 ]]; then
    sed -n '2,38p' "$0" | sed 's/^# \?//'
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

for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_trace_ilp_comparison_poisson] ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2
        exit 1
    fi
done

shopt -s nullglob
csv_files=( "$TRACE_ROOT"/maf_peak30_*.csv )
shopt -u nullglob

if [[ ${#csv_files[@]} -eq 0 ]]; then
    echo "[run_trace_ilp_comparison_poisson] ERROR: no CSV files found under $TRACE_ROOT" >&2
    exit 1
fi

OUTPUT_DIR="outputs/ilp_comparison"
mkdir -p "$OUTPUT_DIR"

DATE_ONLY="$(date +%Y%m%d)"
TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
RESULT_CSV="${OUTPUT_DIR}/trace_ilp_poisson_${TIMESTAMP}.csv"

echo "rate_label,csv_path,trace_seconds,csv_total_tasks,scheduler,total_tasks,\
success_count,goodput_pct,slo_violation_pct,throughput_rps,latency_p25_ms,\
latency_p50_ms,latency_p75_ms,latency_p95_ms,latency_p99_ms,\
latency_avg_ms,avg_utilization_pct" > "$RESULT_CSV"

append_failure_rows() {
    local rate_label="$1"
    local csv_path="$2"
    local trace_seconds="$3"
    local csv_total_tasks="$4"

    for scheduler in "CocoServe-DistILP" "CocoServe-HerdILP" "CocoServe-DistUrgencyILP"; do
        echo "${rate_label},${csv_path},${trace_seconds},${csv_total_tasks},${scheduler},0,0,0,100,0,0,0,0,0,0,0,0" >> "$RESULT_CSV"
    done
}

echo ""
echo "================================================================"
echo "  ILP 变体 Poisson Trace 对比 (send_method=2)"
echo "  Trace root : $TRACE_ROOT"
echo "  SLO        : ${SLO_MS}ms"
echo "  Runs/trace : ${RUN_NUM}"
echo "  Output dir : $OUTPUT_DIR"
echo "  Result CSV : $RESULT_CSV"
echo "================================================================"

TOTAL_FILES=${#csv_files[@]}
FILE_IDX=0

TMP_AVG_DIR="/tmp/cocoserve_ilp_avg_$$"
mkdir -p "$TMP_AVG_DIR"
trap 'rm -rf "$TMP_AVG_DIR"; rm -f /tmp/cocoserve_ilp_cmp_$$_*.csv' EXIT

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

        TMP_CMP="/tmp/cocoserve_ilp_cmp_$$_${FILE_IDX}_${run_idx}.csv"

        set +e
        env BUILD="$BUILD" PORT="$PORT" SERVER_IP="$SERVER_IP" \
            PROFILER="$PROFILER" IMAGE_PATH="$IMAGE_PATH" \
            WORKLOAD_CSV="$csv_path" SLEEP_START="$SLEEP_START" \
            COMPARISON_OUT="$TMP_CMP" \
            bash "$SCRIPT_DIR/run_ilp_benchmark.sh" \
            "$WORKER_NUM" "${WORKER_ARGS[@]}" \
            "$SLO_MS" "$trace_seconds" 2
        benchmark_exit=$?
        set -e

        if [[ $benchmark_exit -ne 0 || ! -f "$TMP_CMP" ]]; then
            echo "[run_trace_ilp_comparison_poisson] WARNING: run ${run_idx} failed for $csv_path" >&2
            any_run_failed=true
            break
        fi

        run_comparison_files+=("$TMP_CMP")
    done

    if [[ "$any_run_failed" == true || ${#run_comparison_files[@]} -eq 0 ]]; then
        echo "[run_trace_ilp_comparison_poisson] WARNING: all/some runs failed for $csv_path, writing zeros" >&2
        append_failure_rows "$rate_label" "$csv_path" "$trace_seconds" "$csv_total_tasks"
        continue
    fi

    # ---- 对多次运行结果取平均，写入 RESULT_CSV ----
    awk -F',' -v OFS=',' \
        -v rate_label="$rate_label" \
        -v csv_path="$csv_path" \
        -v trace_seconds="$trace_seconds" \
        -v csv_total_tasks="$csv_total_tasks" \
        -v n="${#run_comparison_files[@]}" '
        NR==1 { next }
        NF > 0 {
            sched = $1
            sum_total[sched]   += $2
            sum_success[sched] += $3
            sum_goodput[sched] += $4
            sum_slovio[sched]  += $5
            sum_tput[sched]    += $6
            sum_p25[sched]     += $7
            sum_p50[sched]     += $8
            sum_p75[sched]     += $9
            sum_p95[sched]     += $10
            sum_p99[sched]     += $11
            sum_avg_lat[sched] += $12
            sum_util[sched]    += $13
            count[sched]++
        }
        END {
            order[1]="CocoServe-DistILP"
            order[2]="CocoServe-HerdILP"
            order[3]="CocoServe-DistUrgencyILP"
            for (i=1; i<=3; i++) {
                s = order[i]
                c = (count[s] > 0) ? count[s] : 1
                printf "%s,%s,%s,%s,%s,%.3f,%.0f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.1f\n",
                    rate_label, csv_path, trace_seconds, csv_total_tasks, s,
                    sum_total[s]/c, sum_success[s]/c,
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
echo "  ILP 对比 Poisson trace benchmark 完成！结果写入: $RESULT_CSV"
echo "  共 $(awk 'NR>1' "$RESULT_CSV" | wc -l) 行数据"
echo "================================================================"

# ================================================================
# 生成额外的对比 CSV
# ================================================================

CSV_A="${OUTPUT_DIR}/comparison_${DATE_ONLY}_ilp_tasknum_vs_goodput.csv"
{ echo "task_num,DistILP_goodput_pct,HerdILP_goodput_pct,DistUrgencyILP_goodput_pct"
  awk -F',' '
    NR==1 { next }
    NF > 0 {
        key = $4; sched = $5
        data[key SUBSEP sched] = $8
        keys[key] = 1
    }
    END {
        for (k in keys)
            printf "%s,%.2f,%.2f,%.2f\n", k,
                data[k SUBSEP "CocoServe-DistILP"]+0,
                data[k SUBSEP "CocoServe-HerdILP"]+0,
                data[k SUBSEP "CocoServe-DistUrgencyILP"]+0
    }
  ' "$RESULT_CSV" | sort -t',' -k1,1n
} > "$CSV_A"
echo "  task_num vs goodput_pct        : $CSV_A"

CSV_B="${OUTPUT_DIR}/comparison_${DATE_ONLY}_ilp_tasknum_vs_utilization.csv"
{ echo "task_num,DistILP_utilization_pct,HerdILP_utilization_pct,DistUrgencyILP_utilization_pct"
  awk -F',' '
    NR==1 { next }
    NF > 0 {
        key = $4; sched = $5
        data[key SUBSEP sched] = $17
        keys[key] = 1
    }
    END {
        for (k in keys)
            printf "%s,%.1f,%.1f,%.1f\n", k,
                data[k SUBSEP "CocoServe-DistILP"]+0,
                data[k SUBSEP "CocoServe-HerdILP"]+0,
                data[k SUBSEP "CocoServe-DistUrgencyILP"]+0
    }
  ' "$RESULT_CSV" | sort -t',' -k1,1n
} > "$CSV_B"
echo "  task_num vs utilization_pct    : $CSV_B"

CSV_C="${OUTPUT_DIR}/comparison_${DATE_ONLY}_ilp_tasknum_vs_p99.csv"
{ echo "task_num,DistILP_p99_ms,HerdILP_p99_ms,DistUrgencyILP_p99_ms"
  awk -F',' '
    NR==1 { next }
    NF > 0 {
        key = $4; sched = $5
        data[key SUBSEP sched] = $15
        keys[key] = 1
    }
    END {
        for (k in keys)
            printf "%s,%.1f,%.1f,%.1f\n", k,
                data[k SUBSEP "CocoServe-DistILP"]+0,
                data[k SUBSEP "CocoServe-HerdILP"]+0,
                data[k SUBSEP "CocoServe-DistUrgencyILP"]+0
    }
  ' "$RESULT_CSV" | sort -t',' -k1,1n
} > "$CSV_C"
echo "  task_num vs p99_ms             : $CSV_C"

echo ""

# ---- 汇总打印：三种 ILP 之间的 goodput 对比 ----
echo "=== 汇总：三种 ILP goodput_pct 对比 ==="
echo ""
printf "%-12s %-20s %-20s %-25s\n" "rate" "DistILP%" "HerdILP%" "DistUrgencyILP%"
awk -F',' '
    NR==1 { next }
    $5=="CocoServe-DistILP"         { dist[$1]=$8 }
    $5=="CocoServe-HerdILP"         { herd[$1]=$8 }
    $5=="CocoServe-DistUrgencyILP"  { urg[$1]=$8 }
    END {
        for (k in dist) {
            printf "%-12s %-20.2f %-20.2f %-25.2f\n", k, dist[k]+0, herd[k]+0, urg[k]+0
        }
    }
' "$RESULT_CSV" | sort

# ================================================================
# 生成 ilp_diff.md
# ================================================================

ILP_DIFF_MD="ilp_diff.md"

WORKER_DESC=""
for ((i=0; i<WORKER_NUM; i++)); do
    if [[ -n "$WORKER_DESC" ]]; then WORKER_DESC+=", "; fi
    WORKER_DESC+="${WORKER_ARGS[$((i*2))]}×${WORKER_ARGS[$((i*2+1))]}"
done

echo ""
echo "================================================================"
echo "  正在生成 $ILP_DIFF_MD ..."
echo "================================================================"

# ---- 用 awk 生成 markdown 表格（使用 SUBSEP 多键数组，兼容 POSIX awk）----
awk -F',' \
    -v slo_ms="$SLO_MS" -v run_num="$RUN_NUM" \
    -v result_csv="$RESULT_CSV" \
    -v worker_desc="$WORKER_DESC" \
    -v timestamp="$(date '+%Y-%m-%d %H:%M:%S')" \
'
NR==1 { next }
NF > 0 {
    sched = $5; rate = $1
    goodput[rate SUBSEP sched] = $8+0
    slovio[rate SUBSEP sched]  = $9+0
    tput[rate SUBSEP sched]    = $10+0
    p50[rate SUBSEP sched]     = $12+0
    p99[rate SUBSEP sched]     = $15+0
    util[rate SUBSEP sched]    = $17+0
    rates[rate] = 1
}
END {
    # collect and insertion-sort rate keys numerically
    n = 0
    for (r in rates) { sorted[++n] = r }
    for (i=2; i<=n; i++) {
        v=sorted[i]; j=i-1
        while (j>=1 && sorted[j]+0 > v+0) { sorted[j+1]=sorted[j]; j-- }
        sorted[j+1]=v
    }

    print "# CocoServe ILP 变体对比实验报告"
    print ""
    print "## 实验配置"
    print ""
    print "| 参数 | 值 |"
    print "| --- | --- |"
    print "| 脚本 | `scripts/run_trace_ilp_comparison_poisson.sh` |"
    print "| Workers | " worker_desc " |"
    print "| SLO | " slo_ms " ms |"
    print "| 每 trace 重复次数 | " run_num " |"
    print "| 结果文件 | `" result_csv "` |"
    print "| 生成时间 | " timestamp " |"
    print ""
    print "## 三种 ILP 变体简介"
    print ""
    print "| 变体 | Scheduler Type | 控制目标 | 核心思路 |"
    print "| --- | --- | --- | --- |"
    print "| **CocoServe-DistILP** | 4 | 最大化最小覆盖率 | `need[m][j]=rate[m]/tp[m][j]`，设备类型感知，EMA 到达率，无实时 urgency |"
    print "| **CocoServe-HerdILP** | 9 | 最大化最小分配比 | SPT urgency 系数耦合约束，来自 Shepherd 的 HERD ILP |"
    print "| **CocoServe-DistUrgencyILP** | 10 | 最大化最小覆盖率（urgency 加权） | `need[m][j]=rate[m]·urgency[m]/tp[m][j]`，urgency=1+9·elapsed_frac（实验性） |"
    print ""
    print "详细公式见 [ilp.md](ilp.md)。"
    print ""

    # ---- goodput 表 ----
    print "## Goodput（满足 SLO 的任务百分比）"
    print ""
    print "| rate | DistILP% | HerdILP% | DistUrgencyILP% | HerdILP vs DistILP | UrgILP vs DistILP |"
    print "| --- | ---: | ---: | ---: | ---: | ---: |"
    for (ri=1; ri<=n; ri++) {
        r = sorted[ri]
        d = goodput[r SUBSEP "CocoServe-DistILP"]+0
        h = goodput[r SUBSEP "CocoServe-HerdILP"]+0
        u = goodput[r SUBSEP "CocoServe-DistUrgencyILP"]+0
        printf "| %s | %.2f | %.2f | %.2f | %+.2f | %+.2f |\n", r, d, h, u, h-d, u-d
    }
    print ""

    # ---- slo_violation 表 ----
    print "## SLO 违约率 (%)"
    print ""
    print "| rate | DistILP | HerdILP | DistUrgencyILP |"
    print "| --- | ---: | ---: | ---: |"
    for (ri=1; ri<=n; ri++) {
        r = sorted[ri]
        printf "| %s | %.2f | %.2f | %.2f |\n", r,
            slovio[r SUBSEP "CocoServe-DistILP"]+0,
            slovio[r SUBSEP "CocoServe-HerdILP"]+0,
            slovio[r SUBSEP "CocoServe-DistUrgencyILP"]+0
    }
    print ""

    # ---- p99 表 ----
    print "## P99 延迟 (ms)"
    print ""
    print "| rate | DistILP | HerdILP | DistUrgencyILP |"
    print "| --- | ---: | ---: | ---: |"
    for (ri=1; ri<=n; ri++) {
        r = sorted[ri]
        printf "| %s | %.1f | %.1f | %.1f |\n", r,
            p99[r SUBSEP "CocoServe-DistILP"]+0,
            p99[r SUBSEP "CocoServe-HerdILP"]+0,
            p99[r SUBSEP "CocoServe-DistUrgencyILP"]+0
    }
    print ""

    # ---- p50 表 ----
    print "## P50 延迟 (ms)"
    print ""
    print "| rate | DistILP | HerdILP | DistUrgencyILP |"
    print "| --- | ---: | ---: | ---: |"
    for (ri=1; ri<=n; ri++) {
        r = sorted[ri]
        printf "| %s | %.1f | %.1f | %.1f |\n", r,
            p50[r SUBSEP "CocoServe-DistILP"]+0,
            p50[r SUBSEP "CocoServe-HerdILP"]+0,
            p50[r SUBSEP "CocoServe-DistUrgencyILP"]+0
    }
    print ""

    # ---- utilization 表 ----
    print "## 平均 Worker 利用率 (%)"
    print ""
    print "| rate | DistILP | HerdILP | DistUrgencyILP |"
    print "| --- | ---: | ---: | ---: |"
    for (ri=1; ri<=n; ri++) {
        r = sorted[ri]
        printf "| %s | %.1f | %.1f | %.1f |\n", r,
            util[r SUBSEP "CocoServe-DistILP"]+0,
            util[r SUBSEP "CocoServe-HerdILP"]+0,
            util[r SUBSEP "CocoServe-DistUrgencyILP"]+0
    }
    print ""

    # ---- throughput 表 ----
    print "## 有效吞吐量 (rps)"
    print ""
    print "| rate | DistILP | HerdILP | DistUrgencyILP |"
    print "| --- | ---: | ---: | ---: |"
    for (ri=1; ri<=n; ri++) {
        r = sorted[ri]
        printf "| %s | %.0f | %.0f | %.0f |\n", r,
            tput[r SUBSEP "CocoServe-DistILP"]+0,
            tput[r SUBSEP "CocoServe-HerdILP"]+0,
            tput[r SUBSEP "CocoServe-DistUrgencyILP"]+0
    }
    print ""

    # ---- 分析占位 ----
    print "## 分析"
    print ""
    print "<!-- 结果自动生成，请在此处补充具体分析 -->"
    print ""
    print "### Goodput 趋势"
    print ""
    print "- **低负载**："
    print "- **中高负载**："
    print "- **过载**："
    print ""
    print "### 结论"
    print ""
    print "- 推荐配置："
}
' "$RESULT_CSV" > "$ILP_DIFF_MD"

echo "  ilp_diff.md 已生成: $ILP_DIFF_MD"
echo ""
