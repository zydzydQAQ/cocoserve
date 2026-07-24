#!/usr/bin/env bash
# scripts/run_benefit_heterogeneous.sh
#
# CocoServe 控制平面（Phase 1）异构感知消融实验（Experiment C）
# 对比：HERD ILP（异构不感知，SHEPHERD 方案）vs Distance ILP（CocoServe 真实 ILP）
#
# 实验设计：
#   集群：固定 3 mlu100 + 2 mlu270（共 5 workers）
#   工作负载：MAF Poisson trace，send_method=2，固定 task_num
#
#   三种调度器变体：
#     1 = Clockwork          (EDF 基线，无 ILP)
#     9 = CocoServe-HerdILP  (HERD ILP，与 SHEPHERD 控制平面相同，不感知设备差异)
#     4 = CocoServe          (Distance ILP，CocoServe 真实控制平面，感知异构设备吞吐差异)
#
#   SLO 扫描：SLO_LIST（默认 "50 100 150 200 250 300"）
#
# 预期结论：
#   Distance ILP 在异构集群上能将高吞吐模型路由到更快设备（如 mlu270 对某模型更快），
#   在相同 SLO 下满足更多请求；HERD ILP 忽略设备差异，产生次优的模型-设备配对。
#
# 输出：
#   outputs/benefit_heterogeneous/benefit_heterogeneous_<TIMESTAMP>.csv
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/run_benefit_heterogeneous.sh
#
# 可选环境变量：
#   SLO_LIST       : 空格分隔的 SLO 列表（ms，默认 "50 100 150 200 250 300"）
#   N_MLU100       : mlu100 worker 数量（默认 3）
#   N_MLU270       : mlu270 worker 数量（默认 2）
#   N_RUNS         : 每配置重复次数（默认 3）
#   TRACE_POISSON  : Poisson trace CSV 路径
#   BUILD          : 构建目录（默认 ./build）
#   PORT           : 端口号（默认 19904）
#   SERVER_IP      : 服务器 IP（默认 127.0.0.1）
#   PROFILER       : profiler CSV（默认 config/profiler.csv）
#   IMAGE_PATH     : 图片路径（默认 /dev/null）
#   SLEEP_START    : server/worker 启动等待秒数（默认 3）
#   HETERO_FILE    : 续跑时指定已有 CSV 路径

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

# ── 环境变量 ──────────────────────────────────────────────────────────────────
BUILD="${BUILD:-./build}"
PORT="${PORT:-19904}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-3}"
N_RUNS="${N_RUNS:-3}"

N_MLU100="${N_MLU100:-3}"
N_MLU270="${N_MLU270:-2}"

IFS=' ' read -r -a SLO_LIST <<< "${SLO_LIST:-50 100 150 200 250 300}"

TRACE_POISSON="${TRACE_POISSON:-inputs/generated_workloads/poisson/maf_peak30_32k.csv}"

# ── 调度器变体映射 ────────────────────────────────────────────────────────────
declare -A SCHED_NAME
SCHED_NAME[1]="Clockwork"
SCHED_NAME[9]="CocoServe-HerdILP"
SCHED_NAME[4]="CocoServe"

SCHED_IDS=(1 9 4)  # baseline → HERD ILP → Distance ILP

# ── 检查二进制 ────────────────────────────────────────────────────────────────
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[benefit_heterogeneous] ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2
        exit 1
    fi
done

# ── 检查 trace 文件 ────────────────────────────────────────────────────────────
if [[ ! -f "$TRACE_POISSON" ]]; then
    echo "[benefit_heterogeneous] ERROR: TRACE_POISSON not found: $TRACE_POISSON" >&2
    echo "  Run: python3 scripts/gen_maf_workloads.py  (or set TRACE_POISSON env var)" >&2
    exit 1
fi
TASK_NUM="$(awk 'NF {count++} END {print count+0}' "$TRACE_POISSON")"

OUTPUT_DIR="outputs/benefit_heterogeneous"
mkdir -p "$OUTPUT_DIR"

# ── 定位或新建 CSV（断点续跑支持）────────────────────────────────────────────
HEADER="slo_ms,scheduler,goodput_rps,success_count,total_tasks,\
goodput_pct,avg_utilization_pct,latency_p50_ms,latency_p95_ms,latency_p99_ms,latency_avg_ms"

if [[ -n "${HETERO_FILE:-}" ]]; then
    if [[ ! -f "$HETERO_FILE" ]]; then
        echo "[benefit_heterogeneous] ERROR: HETERO_FILE '$HETERO_FILE' not found." >&2
        exit 1
    fi
    echo "[benefit_heterogeneous] 续跑模式：$HETERO_FILE"
else
    LATEST="$(ls -t "$OUTPUT_DIR"/benefit_heterogeneous_*.csv 2>/dev/null | head -1 || true)"
    if [[ -n "$LATEST" ]]; then
        echo "[benefit_heterogeneous] 发现已有文件: $LATEST，自动续跑。"
        echo "[benefit_heterogeneous] 如需全新运行，请删除该文件后重试。"
        HETERO_FILE="$LATEST"
    else
        TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
        HETERO_FILE="$OUTPUT_DIR/benefit_heterogeneous_${TIMESTAMP}.csv"
        echo "$HEADER" > "$HETERO_FILE"
        echo "[benefit_heterogeneous] 新建结果文件: $HETERO_FILE"
    fi
fi

TOTAL_W=$(( N_MLU100 + N_MLU270 ))

echo ""
echo "================================================================"
echo "  CocoServe Phase-1 Heterogeneous ILP Ablation (Experiment C)"
echo "  Distance ILP vs HERD ILP on heterogeneous cluster"
echo "  Cluster        : ${N_MLU100} mlu100 + ${N_MLU270} mlu270 = ${TOTAL_W} workers"
echo "  SLO sweep      : ${SLO_LIST[*]} ms"
echo "  Schedulers     : ${SCHED_IDS[*]}"
echo "  N_RUNS         : ${N_RUNS}"
echo "  Trace (Poisson): $TRACE_POISSON  ($TASK_NUM lines)"
echo "  Output         : $HETERO_FILE"
echo "================================================================"

# ── 辅助函数 ─────────────────────────────────────────────────────────────────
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

already_done() {
    local slo="$1" sched="$2"
    awk -F',' -v s="$slo" -v sc="$sched" \
        'NR>1 && $1==s && $2==sc {found=1; exit} END{exit !found}' \
        "$HETERO_FILE" 2>/dev/null
}

CLIENT_METRICS_FILE="/tmp/csw_benefit_hetero_$$.txt"
trap 'rm -f "$CLIENT_METRICS_FILE"' EXIT

TOTAL_CONFIGS=$(( ${#SLO_LIST[@]} * ${#SCHED_IDS[@]} ))
CONFIG_IDX=0

# ── 主循环：SLO × 调度器 ─────────────────────────────────────────────────────
for SLO in "${SLO_LIST[@]}"; do
    ALL_DONE=true
    for ID in "${SCHED_IDS[@]}"; do
        if ! already_done "$SLO" "${SCHED_NAME[$ID]}"; then
            ALL_DONE=false
            break
        fi
    done
    if $ALL_DONE; then
        echo "  [跳过] SLO=${SLO}ms 已全部完成"
        continue
    fi

    for ID in "${SCHED_IDS[@]}"; do
        NAME="${SCHED_NAME[$ID]}"
        CONFIG_IDX=$(( CONFIG_IDX + 1 ))

        if already_done "$SLO" "$NAME"; then
            echo "  [跳过] SLO=${SLO}ms  Scheduler=${NAME} 已完成"
            continue
        fi

        echo ""
        echo "----------------------------------------------------------------"
        echo "  [${CONFIG_IDX}/${TOTAL_CONFIGS}]  SLO=${SLO}ms  Scheduler=${NAME} (type=${ID})"
        echo "----------------------------------------------------------------"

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
                echo "  [ERROR] server_main 启动失败，跳过" >&2
                continue
            fi

            # 启动异构 worker 组
            "$BUILD/worker_main" "$SERVER_IP" "$PORT" mlu100 "$N_MLU100" "$PROFILER" &
            W1_PID=$!
            "$BUILD/worker_main" "$SERVER_IP" "$PORT" mlu270 "$N_MLU270" "$PROFILER" &
            W2_PID=$!
            sleep "$SLEEP_START"

            # 运行 client
            set +e
            "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
                "$SLO" "$TASK_NUM" 2 "$TRACE_POISSON" \
                2>&1 | tee "$CLIENT_METRICS_FILE"
            CLIENT_EXIT=${PIPESTATUS[0]}
            set -e

            if [[ $CLIENT_EXIT -ne 0 ]]; then
                echo "  [WARN] client_main exit code $CLIENT_EXIT" >&2
            fi

            if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
                echo "  [WARN] run ${run}: no metrics detected, skipping" >&2
                stop_processes "$SERVER_PID" "$W1_PID" "$W2_PID"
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

            stop_processes "$SERVER_PID" "$W1_PID" "$W2_PID"
            sleep 2
        done  # runs

        if [[ $valid_runs -eq 0 ]]; then
            echo "  [ERROR] $NAME 所有 ${N_RUNS} 次运行均失败" >&2
            echo "$SLO,$NAME,0,0,0,0,0,0,0,0,0" >> "$HETERO_FILE"
            continue
        fi

        avg_total=$(( acc_total   / valid_runs ))
        avg_success=$(( acc_success / valid_runs ))
        goodput_pct=$(awk "BEGIN{printf \"%.2f\", \
            ($avg_success > 0 && $avg_total > 0) ? ($avg_success/$avg_total)*100 : 0}")
        avg_tput=$(awk    "BEGIN{printf \"%.3f\", $acc_tput    / $valid_runs}")
        avg_p50=$(awk     "BEGIN{printf \"%.3f\", $acc_p50     / $valid_runs}")
        avg_p95=$(awk     "BEGIN{printf \"%.3f\", $acc_p95     / $valid_runs}")
        avg_p99=$(awk     "BEGIN{printf \"%.3f\", $acc_p99     / $valid_runs}")
        avg_lat=$(awk     "BEGIN{printf \"%.3f\", $acc_avg_lat / $valid_runs}")
        avg_util=$(awk    "BEGIN{printf \"%.1f\", $acc_util    / $valid_runs}")

        echo "$SLO,$NAME,$avg_tput,$avg_success,$avg_total,\
$goodput_pct,$avg_util,$avg_p50,$avg_p95,$avg_p99,$avg_lat" \
            >> "$HETERO_FILE"

        echo "  -> [avg ${valid_runs}/${N_RUNS}runs] goodput=${goodput_pct}%  tput=${avg_tput} req/s  util=${avg_util}%  p99=${avg_p99}ms"
    done  # schedulers
done  # SLOs

echo ""
echo "================================================================"
echo "  Experiment C 完成！结果: $HETERO_FILE"
echo "  $(awk 'NR>1' "$HETERO_FILE" | wc -l) 行数据"
echo "  绘图命令："
echo "    python3 scripts/plot_benefit_heterogeneous.py $HETERO_FILE"
echo "================================================================"
