#!/usr/bin/env bash
# scripts/run_benefit_controlplane.sh
#
# CocoServe Distance ILP 分组策略消融实验（负载扫描版）
#
# 实验设计：
#   X 轴: 到达率 (k req/s)，通过不同 Poisson trace 文件实现
#         默认扫描点：2k / 4k / 8k / 16k / 32k req/s
#   Y 轴: goodput_pct（在 SLO 内完成的请求比例，%）
#
#   异构集群：固定 30 mlu100 + 20 mlu270（W=50，3:2 比例，W>M=11 保证有意义的 ILP 分组）
#
#   异构感知 Profiler（config/profiler_het.csv）：
#     轻型模型（alexnet/mobileNet/resnet18/squeezenet）：mlu100 峰值吞吐 1.25-1.33× > mlu270
#     重型模型（inception_v3/resnet152/vgg16/vgg19）：mlu270 峰值吞吐 6× > mlu100
#     "交叉设备偏好"使 Distance ILP 路由优化可见。
#
#   三种调度器变体：
#     7 = CocoServe-G1   (num_groups=1, 退化为全局在线策略)
#     8 = CocoServe-GInf (num_groups=999, 每 Worker 独占一组)
#     4 = CocoServe      (num_groups=auto, Distance ILP 最优分组, G=11 组)
#
# 可选环境变量：
#   ARRIVAL_RATES_K    : 空格分隔的到达率列表（默认 "2 4 8 16 32"）
#   SLO_MS             : SLO 毫秒数（默认 250）
#   N_RUNS             : 重复次数（默认 3）
#   PROFILER           : profiler 路径（默认 config/profiler_het.csv）
#   BUILD              : 构建目录（默认 ./build）
#   PORT               : 端口（默认 19903）
#   SERVER_IP          : 服务器 IP（默认 127.0.0.1）
#   IMAGE_PATH         : 图片路径（默认 /dev/null）
#   SLEEP_START        : 启动等待秒数（默认 5）
#   CONTROLPLANE_FILE  : 续跑时指定已有 CSV 路径

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

BUILD="${BUILD:-./build}"
PORT="${PORT:-19903}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler_het.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-5}"
N_RUNS="${N_RUNS:-3}"
SLO_MS="${SLO_MS:-250}"

N_MLU100=30
N_MLU270=20

IFS=' ' read -r -a ARRIVAL_RATES_K <<< "${ARRIVAL_RATES_K:-2 4 8 16 32}"

TRACE_DIR="inputs/generated_workloads/poisson"

declare -A SCHED_NAME
SCHED_NAME[7]="CocoServe-G1"
SCHED_NAME[8]="CocoServe-GInf"
SCHED_NAME[4]="CocoServe"

SCHED_IDS=(7 8 4)

for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[run_benefit_controlplane] ERROR: $BUILD/$BIN not found." >&2
        exit 1
    fi
done

if [[ ! -f "$PROFILER" ]]; then
    echo "[run_benefit_controlplane] ERROR: PROFILER not found: $PROFILER" >&2
    exit 1
fi

for RATE_K in "${ARRIVAL_RATES_K[@]}"; do
    TRACE="$TRACE_DIR/maf_peak30_${RATE_K}k.csv"
    if [[ ! -f "$TRACE" ]]; then
        echo "[run_benefit_controlplane] ERROR: trace not found: $TRACE" >&2
        exit 1
    fi
done

OUTPUT_DIR="outputs/benefit_controlplane"
mkdir -p "$OUTPUT_DIR"

HEADER="arrival_rate_k,scheduler,goodput_rps,success_count,total_tasks,goodput_pct,avg_utilization_pct,latency_p50_ms,latency_p95_ms,latency_p99_ms,latency_avg_ms"

if [[ -n "${CONTROLPLANE_FILE:-}" ]]; then
    if [[ ! -f "$CONTROLPLANE_FILE" ]]; then
        echo "[run_benefit_controlplane] ERROR: CONTROLPLANE_FILE '$CONTROLPLANE_FILE' not found." >&2
        exit 1
    fi
    echo "[run_benefit_controlplane] 续跑模式：$CONTROLPLANE_FILE"
else
    LATEST="$(ls -t "$OUTPUT_DIR"/benefit_controlplane_*.csv 2>/dev/null | head -1 || true)"
    if [[ -n "$LATEST" ]]; then
        FIRST_COL="$(awk -F',' 'NR==1{print $1}' "$LATEST")"
        if [[ "$FIRST_COL" == "arrival_rate_k" ]]; then
            echo "[run_benefit_controlplane] 发现已有文件: $LATEST，自动续跑。"
            CONTROLPLANE_FILE="$LATEST"
        else
            echo "[run_benefit_controlplane] 已有文件格式不兼容（首列=$FIRST_COL），新建文件。"
            TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
            CONTROLPLANE_FILE="$OUTPUT_DIR/benefit_controlplane_${TIMESTAMP}.csv"
            echo "$HEADER" > "$CONTROLPLANE_FILE"
            echo "[run_benefit_controlplane] 新建结果文件: $CONTROLPLANE_FILE"
        fi
    else
        TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
        CONTROLPLANE_FILE="$OUTPUT_DIR/benefit_controlplane_${TIMESTAMP}.csv"
        echo "$HEADER" > "$CONTROLPLANE_FILE"
        echo "[run_benefit_controlplane] 新建结果文件: $CONTROLPLANE_FILE"
    fi
fi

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
    sleep 2
}

metrics_val() {
    awk -F',' -v key="$1" '$1==key{print $2}' "$CLIENT_METRICS_FILE" | tr -d '[:space:]'
}

already_done() {
    local rate_k="$1" sched="$2"
    awk -F',' -v r="$rate_k" -v s="$sched" \
        'NR>1 && $1==r && $2==s {found=1; exit} END{exit !found}' \
        "$CONTROLPLANE_FILE" 2>/dev/null
}

echo ""
echo "================================================================"
echo "  CocoServe Distance ILP Grouping Ablation — Load Sweep"
echo "  Arrival rates (k/s): ${ARRIVAL_RATES_K[*]}"
echo "  Cluster (fixed)    : ${N_MLU100} mlu100 + ${N_MLU270} mlu270 (W=50)"
echo "  Schedulers         : G1(7) GInf(8) CocoServe(4)"
echo "  SLO                : ${SLO_MS}ms    N_RUNS: ${N_RUNS}"
echo "  Profiler           : $PROFILER"
echo "  Output             : $CONTROLPLANE_FILE"
echo "================================================================"

CLIENT_METRICS_FILE="/tmp/csw_benefit_cp_$$.txt"
trap 'rm -f "$CLIENT_METRICS_FILE"' EXIT

TOTAL_CONFIGS=$(( ${#ARRIVAL_RATES_K[@]} * ${#SCHED_IDS[@]} ))
CONFIG_IDX=0

for RATE_K in "${ARRIVAL_RATES_K[@]}"; do
    TRACE="$TRACE_DIR/maf_peak30_${RATE_K}k.csv"
    TASK_NUM="$(awk 'NF {count++} END {print count+0}' "$TRACE")"

    echo ""
    echo "================================================================"
    echo "  ArrivalRate=${RATE_K}k req/s  trace=${TRACE}  task_num=${TASK_NUM}"
    echo "================================================================"

    ALL_DONE=true
    for ID in "${SCHED_IDS[@]}"; do
        if ! already_done "$RATE_K" "${SCHED_NAME[$ID]}"; then
            ALL_DONE=false
            break
        fi
    done
    if $ALL_DONE; then
        echo "  [跳过] ArrivalRate=${RATE_K}k 已全部完成"
        continue
    fi

    for ID in "${SCHED_IDS[@]}"; do
        NAME="${SCHED_NAME[$ID]}"
        CONFIG_IDX=$(( CONFIG_IDX + 1 ))

        if already_done "$RATE_K" "$NAME"; then
            echo "  [跳过] ${NAME} 已完成"
            continue
        fi

        echo ""
        echo "  [$CONFIG_IDX/$TOTAL_CONFIGS]  Scheduler=${NAME} (type=${ID})  Rate=${RATE_K}k req/s"

        acc_total=0; acc_success=0; acc_tput=0
        acc_p50=0; acc_p95=0; acc_p99=0
        acc_avg_lat=0; acc_util=0
        valid_runs=0

        for ((run=1; run<=N_RUNS; run++)); do
            echo "  [run ${run}/${N_RUNS}]"
            kill_strays

            "$BUILD/server_main" "$PORT" "$ID" "$PROFILER" &
            SERVER_PID=$!
            sleep "$SLEEP_START"

            if ! kill -0 "$SERVER_PID" 2>/dev/null; then
                echo "  [ERROR] server_main 启动失败，跳过本次" >&2
                continue
            fi

            "$BUILD/worker_main" "$SERVER_IP" "$PORT" mlu100 "$N_MLU100" "$PROFILER" &
            W1_PID=$!
            "$BUILD/worker_main" "$SERVER_IP" "$PORT" mlu270 "$N_MLU270" "$PROFILER" &
            W2_PID=$!
            sleep "$SLEEP_START"

            set +e
            "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
                "$SLO_MS" "$TASK_NUM" 2 "$TRACE" \
                2>&1 | tee "$CLIENT_METRICS_FILE"
            CLIENT_EXIT=${PIPESTATUS[0]}
            set -e

            if [[ $CLIENT_EXIT -ne 0 ]]; then
                echo "  [WARNING] client_main 退出码 $CLIENT_EXIT" >&2
            fi

            if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_METRICS_FILE" 2>/dev/null; then
                echo "  [WARNING] run ${run} 未检测到 metrics，跳过" >&2
                stop_processes "$SERVER_PID" "$W1_PID" "$W2_PID"
                sleep 2
                continue
            fi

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
        done

        if [[ $valid_runs -eq 0 ]]; then
            echo "  [ERROR] $NAME 所有 ${N_RUNS} 次运行均失败，记录零行" >&2
            echo "$RATE_K,$NAME,0,0,0,0,0,0,0,0,0" >> "$CONTROLPLANE_FILE"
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

        echo "$RATE_K,$NAME,$avg_tput,$avg_success,$avg_total,$goodput_pct,$avg_util,$avg_p50,$avg_p95,$avg_p99,$avg_lat" \
            >> "$CONTROLPLANE_FILE"

        echo "  -> [avg ${valid_runs}/${N_RUNS}runs] goodput_pct=${goodput_pct}%  tput=${avg_tput} req/s  util=${avg_util}%  p99=${avg_p99}ms"
    done
done

echo ""
echo "================================================================"
echo "  Distance ILP Load-Sweep 消融实验完成！结果: $CONTROLPLANE_FILE"
echo "  共 $(awk 'NR>1' "$CONTROLPLANE_FILE" | wc -l) 行数据"
echo "  绘图命令："
echo "    python3 scripts/plot_benefit_controlplane.py $CONTROLPLANE_FILE"
echo "================================================================"
