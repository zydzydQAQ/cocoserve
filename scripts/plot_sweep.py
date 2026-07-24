#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# 若系统未全局安装 pandas/matplotlib，可通过以下方式运行：
#   PYTHONPATH=.pylib MPLCONFIGDIR=/tmp/mpl python3 scripts/plot_sweep.py [sweep_csv]
"""
scripts/plot_sweep.py

读取 run_sweep.sh 生成的聚合 CSV，为每个 (task_num × metric) 组合绘制
折线图（X 轴: SLO，图例: 4 种调度器），按指标分子目录保存到 outputs/ 下。

用法：
    python3 scripts/plot_sweep.py [sweep_csv_path]

    如果不传路径，自动使用 outputs/sweep_*.csv 中最新的文件。

输出文件命名：
    outputs/{metric}/{YYYYMMDD_HHMMSS}_{task_num}tasks_{metric}.png
"""

import os
import sys
import glob

# 确保 matplotlib 配置目录可写（服务器环境常见问题）
if not os.environ.get("MPLCONFIGDIR"):
    os.environ["MPLCONFIGDIR"] = "/tmp/mpl_cfg"
    os.makedirs("/tmp/mpl_cfg", exist_ok=True)

import pandas as pd
import matplotlib
matplotlib.use("Agg")  # 非交互后端，适合服务器环境
import matplotlib.pyplot as plt
from datetime import datetime

# ---- 配置 ----------------------------------------------------------------

METRICS = {
    "goodput_pct":        "Goodput (%)",
    "slo_violation_pct":  "SLO Violation (%)",
    "throughput_rps":     "Effective Throughput (req/s)",
    "latency_p50_ms":     "Latency P50 (ms)",
    "latency_p95_ms":     "Latency P95 (ms)",
    "latency_p99_ms":     "Latency P99 (ms)",
    "latency_avg_ms":     "Average Latency (ms)",
    "avg_utilization_pct":"Worker Utilization (%)",
}

# 固定颜色和标记，使各图风格一致
SCHEDULER_STYLE = {
    "Clockwork": {"color": "#e74c3c", "marker": "o", "linestyle": "-"},
    "Proteus":   {"color": "#3498db", "marker": "s", "linestyle": "--"},
    "Shepherd":  {"color": "#2ecc71", "marker": "^", "linestyle": "-."},
    "CocoServe": {"color": "#9b59b6", "marker": "D", "linestyle": ":"},
}

SCHEDULER_ORDER = ["Clockwork", "Proteus", "Shepherd", "CocoServe"]

# ---- 辅助函数 ------------------------------------------------------------

def find_latest_sweep(search_dir: str) -> str:
    pattern = os.path.join(search_dir, "sweep_*.csv")
    files = sorted(glob.glob(pattern), reverse=True)
    if not files:
        raise FileNotFoundError(
            f"在 {search_dir} 下找不到 sweep_*.csv 文件。\n"
            "请先运行 ./scripts/run_sweep.sh 生成数据。"
        )
    return files[0]


def plot_one(df_pair: pd.DataFrame,
             task_num: int,
             metric: str,
             ylabel: str,
             out_path: str) -> None:
    """为单个 (task_num, metric) 绘制折线图并保存。"""
    fig, ax = plt.subplots(figsize=(8, 5))

    for sched in SCHEDULER_ORDER:
        sub = df_pair[df_pair["scheduler"] == sched].sort_values("slo_ms")
        if sub.empty:
            continue
        style = SCHEDULER_STYLE.get(sched, {})
        ax.plot(
            sub["slo_ms"],
            sub[metric],
            label=sched,
            color=style.get("color"),
            marker=style.get("marker", "o"),
            linestyle=style.get("linestyle", "-"),
            linewidth=1.8,
            markersize=6,
        )

    ax.set_xlabel("SLO (ms)", fontsize=12)
    ax.set_ylabel(ylabel, fontsize=12)
    ax.set_title(f"{ylabel}\n(task_num={task_num:,})", fontsize=13)
    ax.set_xticks(sorted(df_pair["slo_ms"].unique()))
    ax.tick_params(axis="x", rotation=45)
    ax.legend(loc="best", fontsize=10)
    ax.grid(True, linestyle="--", alpha=0.5)

    fig.tight_layout()
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


# ---- 主逻辑 --------------------------------------------------------------

def main():
    # 确定 sweep CSV 路径
    if len(sys.argv) >= 2:
        sweep_csv = sys.argv[1]
        if not os.path.isfile(sweep_csv):
            print(f"[plot_sweep] ERROR: 找不到文件 {sweep_csv}", file=sys.stderr)
            sys.exit(1)
    else:
        # 脚本所在目录的上级（即项目根目录）
        script_dir = os.path.dirname(os.path.abspath(__file__))
        outputs_dir = os.path.join(script_dir, "..", "outputs")
        sweep_csv = find_latest_sweep(os.path.normpath(outputs_dir))
        print(f"[plot_sweep] 自动使用最新 sweep 文件：{sweep_csv}")

    # 读取数据
    df = pd.read_csv(sweep_csv)
    required_cols = {"slo_ms", "task_num", "scheduler"} | set(METRICS.keys())
    missing = required_cols - set(df.columns)
    if missing:
        print(f"[plot_sweep] ERROR: CSV 缺少列：{missing}", file=sys.stderr)
        sys.exit(1)

    # 确保数值类型正确
    for col in ["slo_ms", "task_num"] + list(METRICS.keys()):
        df[col] = pd.to_numeric(df[col], errors="coerce")

    task_nums = sorted(df["task_num"].dropna().unique())
    slo_values = sorted(df["slo_ms"].dropna().unique())

    print(f"[plot_sweep] 任务数：{[int(t) for t in task_nums]}")
    print(f"[plot_sweep] SLO 值：{[int(s) for s in slo_values]}")
    print(f"[plot_sweep] 调度器：{sorted(df['scheduler'].unique())}")

    # 准备输出根目录
    script_dir = os.path.dirname(os.path.abspath(__file__))
    outputs_dir = os.path.join(script_dir, "..", "outputs")

    # 时间戳前缀（本次绘图所有文件共用）
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")

    total = len(task_nums) * len(METRICS)
    done = 0

    for task_num in task_nums:
        df_task = df[df["task_num"] == task_num]
        if df_task.empty:
            continue

        for metric, ylabel in METRICS.items():
            # 跳过全 NaN 指标
            if df_task[metric].isna().all():
                continue

            metric_dir = os.path.join(outputs_dir, metric)
            os.makedirs(metric_dir, exist_ok=True)
            filename = f"{ts}_{int(task_num)}tasks_{metric}.png"
            out_path = os.path.join(metric_dir, filename)

            plot_one(df_task, int(task_num), metric, ylabel, out_path)
            done += 1
            print(f"[plot_sweep] [{done}/{total}] 已保存：outputs/{metric}/{filename}")

    print(f"\n[plot_sweep] 完成！共生成 {done} 张图，保存在 outputs/<metric>/ 各子目录。")


if __name__ == "__main__":
    main()
