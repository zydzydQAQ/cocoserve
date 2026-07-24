#!/usr/bin/env bash
# scripts/run_benefit_dataplane.sh
#
# CocoServe 数据平面（Phase 2）组件优势分析实验
# 对应论文 Figure 11(a) 风格：NWC + 紧迫性加权打分 对吞吐量的贡献
#
# 实验设计：
#   双流合成负载（Two-Stream Synthetic Workload）
#     Stream A：resnet18_v1 为代表的低延迟模型，突发到达（bursty）
#               使用 inputs/two_stream_A.csv（每秒 ~533 个请求，突发模式）
#     Stream B：resnet152_v2 为代表的高延迟模型，稳定到达（stable）
#               使用 inputs/two_stream_B.csv（每秒 200 个请求，均匀模式）
#   两个 client_main 同时连接同一 server，制造模型混合竞争场景。
#
#   四种调度器变体（消融组）：
#     1 = Clockwork           (EDF 基线，无 NWC，无紧迫性加权)
#     5 = CocoServe-NoUrgency (NWC 保留，urgency_alpha=0)
#     6 = CocoServe-NoNWC     (urgency 保留，NWC 关闭)
#     4 = CocoServe           (完整版，NWC + urgency-weighted scoring)
#
#   SLO 扫描：[500, 250, 150, 90] ms
#   Worker：1 个 mlu100（单卡，放大调度决策差异）
#
# 输出：
#   outputs/benefit_dataplane/benefit_dataplane_<TIMESTAMP>.csv
#
# 用法：
#   cd /path/to/cocoserve
#   ./scripts/run_benefit_dataplane.sh
#
# 可选环境变量：
#   SLO_VALUES     : 空格分隔的 SLO 列表（默认 "500 250 150 90"）
#   DURATION_S     : 每次实验持续秒数（默认 60）
#   BURST_SIZE     : Stream A 每次突发的请求数（默认 64）
#   BURST_PERIOD_MS: Stream A 突发周期（默认 120 ms）
#   STABLE_RPS     : Stream B 稳定到达率 req/s（默认 200）
#   DEVICE         : Worker 设备类型（默认 mlu100）
#   N_RUNS         : 每配置重复次数（默认 3）
#   BUILD          : 构建目录（默认 ./build）
#   PORT           : 端口号（默认 19902）
#   SERVER_IP      : 服务器 IP（默认 127.0.0.1）
#   PROFILER       : profiler CSV（默认 config/profiler.csv）
#   IMAGE_PATH     : 图片路径（默认 /dev/null）
#   SLEEP_START    : server/worker 启动等待秒数（默认 3）

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

# ── 环境变量 ──────────────────────────────────────────────────────────────────
BUILD="${BUILD:-./build}"
PORT="${PORT:-19902}"
SERVER_IP="${SERVER_IP:-127.0.0.1}"
PROFILER="${PROFILER:-config/profiler.csv}"
IMAGE_PATH="${IMAGE_PATH:-/dev/null}"
SLEEP_START="${SLEEP_START:-3}"
N_RUNS="${N_RUNS:-3}"
DEVICE="${DEVICE:-mlu100}"

DURATION_S="${DURATION_S:-60}"
BURST_SIZE="${BURST_SIZE:-64}"
BURST_PERIOD_MS="${BURST_PERIOD_MS:-120}"
STABLE_RPS="${STABLE_RPS:-200}"

IFS=' ' read -r -a SLO_VALUES <<< "${SLO_VALUES:-500 250 150 90}"

WORKLOAD_A="inputs/two_stream_A.csv"
WORKLOAD_B="inputs/two_stream_B.csv"

# ── 调度器变体映射 ────────────────────────────────────────────────────────────
declare -A SCHED_NAME
SCHED_NAME[1]="Clockwork"
SCHED_NAME[4]="CocoServe"
SCHED_NAME[5]="CocoServe-NoUrgency"
SCHED_NAME[6]="CocoServe-NoNWC"

SCHED_IDS=(1 5 6 4)  # 对比顺序：baseline → 逐步添加组件 → full

# ── 检查二进制 ────────────────────────────────────────────────────────────────
for BIN in server_main worker_main client_main; do
    if [[ ! -x "$BUILD/$BIN" ]]; then
        echo "[benefit_dataplane] ERROR: $BUILD/$BIN not found. Run 'ninja -C build' first." >&2
        exit 1
    fi
done

# ── 生成双流工作负载 CSV（若不存在）─────────────────────────────────────────
if [[ ! -f "$WORKLOAD_A" ]] || [[ ! -f "$WORKLOAD_B" ]]; then
    echo "[benefit_dataplane] Generating two-stream workloads..."
    python3 scripts/gen_two_stream_workload.py \
        --duration "$DURATION_S" \
        --burst-size "$BURST_SIZE" \
        --burst-period-ms "$BURST_PERIOD_MS" \
        --stable-rps "$STABLE_RPS"
fi

OUTPUT_DIR="outputs/benefit_dataplane"
mkdir -p "$OUTPUT_DIR"

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
OUTPUT_CSV="$OUTPUT_DIR/benefit_dataplane_${TIMESTAMP}.csv"

# ── CSV 表头 ──────────────────────────────────────────────────────────────────
echo "slo_ms,scheduler,\
total_tasks_A,success_A,total_tasks_B,success_B,\
combined_total,combined_success,goodput_pct,\
goodput_rps,avg_utilization_pct" > "$OUTPUT_CSV"

echo ""
echo "================================================================"
echo "  CocoServe Phase-2 Data-Plane Component Ablation"
echo "  (Figure 11(a) analog)"
echo "  SLO sweep      : ${SLO_VALUES[*]} ms"
echo "  Duration/run   : ${DURATION_S}s  (N_RUNS=${N_RUNS})"
echo "  Stream A       : two_stream_A.csv  (bursty, burst_size=${BURST_SIZE}, period=${BURST_PERIOD_MS}ms)"
echo "  Stream B       : two_stream_B.csv  (stable, ${STABLE_RPS} req/s)"
echo "  Device         : ${DEVICE} × 1 worker"
echo "  Schedulers     : ${SCHED_IDS[*]}"
echo "  Output         : $OUTPUT_CSV"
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
    local file="$1" key="$2"
    awk -F',' -v k="$key" '$1==k{print $2}' "$file" | tr -d '[:space:]'
}

CLIENT_A_FILE="/tmp/csw_benefit_dp_A_$$.txt"
CLIENT_B_FILE="/tmp/csw_benefit_dp_B_$$.txt"
trap 'rm -f "$CLIENT_A_FILE" "$CLIENT_B_FILE"' EXIT

TOTAL_CELLS=$(( ${#SLO_VALUES[@]} * ${#SCHED_IDS[@]} ))
CELL_IDX=0

# ── 主循环：SLO × 调度器 ─────────────────────────────────────────────────────
for SLO in "${SLO_VALUES[@]}"; do
    for ID in "${SCHED_IDS[@]}"; do
        NAME="${SCHED_NAME[$ID]}"
        CELL_IDX=$(( CELL_IDX + 1 ))

        echo ""
        echo "----------------------------------------------------------------"
        echo "  [${CELL_IDX}/${TOTAL_CELLS}]  SLO=${SLO}ms  Scheduler=${NAME} (type=${ID})"
        echo "----------------------------------------------------------------"

        # 检查 task_num（= trace 持续秒数）
        TASK_NUM_A="$(awk 'NF {count++} END {print count+0}' "$WORKLOAD_A")"
        TASK_NUM_B="$(awk 'NF {count++} END {print count+0}' "$WORKLOAD_B")"

        acc_total_a=0;  acc_succ_a=0
        acc_total_b=0;  acc_succ_b=0
        acc_util=0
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

            # 启动 1 个 worker
            "$BUILD/worker_main" "$SERVER_IP" "$PORT" "$DEVICE" 1 "$PROFILER" &
            WORKER_PID=$!
            sleep "$SLEEP_START"

            # 并发启动两个 client：Stream A（突发回放）+ Stream B（稳定回放）
            set +e
            "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
                "$SLO" "$TASK_NUM_A" 2 "$WORKLOAD_A" \
                > "$CLIENT_A_FILE" 2>&1 &
            CLIENT_A_PID=$!

            "$BUILD/client_main" "$SERVER_IP" "$PORT" "$IMAGE_PATH" \
                "$SLO" "$TASK_NUM_B" 2 "$WORKLOAD_B" \
                > "$CLIENT_B_FILE" 2>&1 &
            CLIENT_B_PID=$!

            wait "$CLIENT_A_PID"; CA_EXIT=$?
            wait "$CLIENT_B_PID"; CB_EXIT=$?
            set -e

            if [[ $CA_EXIT -ne 0 ]]; then
                echo "  [WARN] client A exit code $CA_EXIT" >&2
            fi
            if [[ $CB_EXIT -ne 0 ]]; then
                echo "  [WARN] client B exit code $CB_EXIT" >&2
            fi

            # 检查是否有 metrics 输出
            if ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_A_FILE" 2>/dev/null || \
               ! grep -q '^\[METRICS_BEGIN\]' "$CLIENT_B_FILE" 2>/dev/null; then
                echo "  [WARN] run ${run}: missing metrics in one or both clients, skipping" >&2
                stop_processes "$SERVER_PID" "$WORKER_PID"
                sleep 2
                continue
            fi

            # 累加指标
            ta="$(metrics_val "$CLIENT_A_FILE" total_tasks)"
            sa="$(metrics_val "$CLIENT_A_FILE" success_count)"
            tb="$(metrics_val "$CLIENT_B_FILE" total_tasks)"
            sb="$(metrics_val "$CLIENT_B_FILE" success_count)"

            acc_total_a=$(( acc_total_a + ${ta:-0} ))
            acc_succ_a=$(( acc_succ_a   + ${sa:-0} ))
            acc_total_b=$(( acc_total_b + ${tb:-0} ))
            acc_succ_b=$(( acc_succ_b   + ${sb:-0} ))

            # Worker 利用率（从任意一个 client 读，因为 worker 是共享的）
            run_util="$(awk -F',' \
                '/^\[WORKERS_BEGIN\]/{f=1;next} /^\[WORKERS_END\]/{f=0} \
                 f && $1!="worker_id" && NF>=4 {s+=$4; n++} \
                 END{if(n>0) printf "%.1f",s/n; else print "0.0"}' \
                "$CLIENT_A_FILE")"
            acc_util=$(awk "BEGIN{printf \"%.1f\", $acc_util + ${run_util:-0}}")

            valid_runs=$(( valid_runs + 1 ))

            stop_processes "$SERVER_PID" "$WORKER_PID"
            sleep 2
        done  # runs

        if [[ $valid_runs -eq 0 ]]; then
            echo "  [ERROR] 所有 ${N_RUNS} 次运行均失败" >&2
            echo "$SLO,$NAME,0,0,0,0,0,0,0,0,0" >> "$OUTPUT_CSV"
            continue
        fi

        avg_ta=$(( acc_total_a / valid_runs ))
        avg_sa=$(( acc_succ_a  / valid_runs ))
        avg_tb=$(( acc_total_b / valid_runs ))
        avg_sb=$(( acc_succ_b  / valid_runs ))
        combined_total=$(( avg_ta + avg_tb ))
        combined_succ=$(( avg_sa + avg_sb ))

        goodput_pct=$(awk "BEGIN{printf \"%.2f\", \
            ($combined_total > 0) ? ($combined_succ/$combined_total)*100 : 0}")
        # 以 DURATION_S 为时间窗口计算 goodput req/s
        goodput_rps=$(awk "BEGIN{printf \"%.2f\", \
            ($combined_succ > 0) ? $combined_succ/$DURATION_S : 0}")
        avg_util=$(awk "BEGIN{printf \"%.1f\", $acc_util / $valid_runs}")

        echo "$SLO,$NAME,$avg_ta,$avg_sa,$avg_tb,$avg_sb,\
$combined_total,$combined_succ,$goodput_pct,$goodput_rps,$avg_util" \
            >> "$OUTPUT_CSV"

        echo "  -> combined goodput=${goodput_pct}%  rps=${goodput_rps}  util=${avg_util}%"
    done  # schedulers
done  # SLO

echo ""
echo "================================================================"
echo "  Phase-2 ablation 完成！结果: $OUTPUT_CSV"
echo "  $(awk 'NR>1' "$OUTPUT_CSV" | wc -l) 行数据"
echo "  绘图命令："
echo "    python3 scripts/plot_benefit_dataplane.py $OUTPUT_CSV"
echo "================================================================"
