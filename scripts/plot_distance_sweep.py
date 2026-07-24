#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# 若系统未全局安装 pandas/matplotlib，可通过以下方式运行：
#   PYTHONPATH=.pylib MPLCONFIGDIR=/tmp/mpl python3 scripts/plot_distance_sweep.py [sweep_csv]
"""
scripts/plot_distance_sweep.py

读取 run_distance_sweep.sh 生成的聚合 CSV，为每个 (task_num × metric) 组合绘制
折线图（X 轴: SLO，图例: Shepherd / CocoServeOptAll / CocoServeOpt5），
每次运行在 results/ 下创建带时间戳的子目录，将所有图写入其中。

用法：
    python3 scripts/plot_distance_sweep.py [distance_sweep_csv_path]

    如果不传路径，自动使用 outputs/distance_sweep_*.csv 中最新的文件。

输出目录：
    results/YYYYMMDD_HHMMSS_distance/
"""

import os
import sys
import glob

if not os.environ.get("MPLCONFIGDIR"):
    os.environ["MPLCONFIGDIR"] = "/tmp/mpl_cfg"
    os.makedirs("/tmp/mpl_cfg", exist_ok=True)

import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from datetime import datetime

# ---- 配置 ----------------------------------------------------------------

METRICS = {
    "goodput_pct":         "Goodput (%)",
    "slo_violation_pct":   "SLO Violation (%)",
    "throughput_rps":      "Effective Throughput (req/s)",
    "latency_p50_ms":      "Latency P50 (ms)",
    "latency_p95_ms":      "Latency P95 (ms)",
    "latency_p99_ms":      "Latency P99 (ms)",
    "latency_avg_ms":      "Average Latency (ms)",
    "avg_utilization_pct": "Worker Utilization (%)",
}

SCHEDULER_STYLE = {
    "Shepherd":        {"color": "#2ecc71", "marker": "^", "linestyle": "-."},
    "CocoServeOptAll": {"color": "#9b59b6", "marker": "D", "linestyle": ":"},
    "CocoServeOpt5":   {"color": "#e67e22", "marker": "o", "linestyle": "-"},
    "CocoServeOpt6":   {"color": "#e74c3c", "marker": "s", "linestyle": "--"},
    "CocoServeOpt7":   {"color": "#3498db", "marker": "v", "linestyle": "-"},
    "CocoServeOpt8":   {"color": "#ff7f0e", "marker": "^", "linestyle": "-"},
}

SCHEDULER_ORDER = ["Shepherd", "CocoServeOptAll", "CocoServeOpt5",
                   "CocoServeOpt6", "CocoServeOpt7", "CocoServeOpt8"]

# ---- 辅助函数 ------------------------------------------------------------

def find_latest_distance_sweep(search_dir: str) -> str:
    patterns = [
        os.path.join(search_dir, "opt8_sweep_*.csv"),
        os.path.join(search_dir, "opt67_sweep_*.csv"),
        os.path.join(search_dir, "distance_sweep_*.csv"),
    ]
    files = []
    for pat in patterns:
        files.extend(glob.glob(pat))
    files = sorted(files, reverse=True)
    if not files:
        raise FileNotFoundError(
            f"在 {search_dir} 下找不到 opt67_sweep_*.csv / distance_sweep_*.csv 文件。\n"
            "请先运行 ./scripts/run_opt67_sweep.sh 或 run_distance_sweep.sh 生成数据。"
        )
    return files[0]


def plot_one(df_task: pd.DataFrame,
             task_num: int,
             metric: str,
             ylabel: str,
             out_path: str) -> None:
    fig, ax = plt.subplots(figsize=(8, 5))

    for sched in SCHEDULER_ORDER:
        sub = df_task[df_task["scheduler"] == sched].sort_values("slo_ms")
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
    ax.set_xticks(sorted(df_task["slo_ms"].unique()))
    ax.tick_params(axis="x", rotation=45)
    ax.legend(loc="best", fontsize=10)
    ax.grid(True, linestyle="--", alpha=0.5)

    fig.tight_layout()
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


# ---- 主逻辑 --------------------------------------------------------------

def main():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    outputs_dir = os.path.normpath(os.path.join(script_dir, "..", "outputs"))

    if len(sys.argv) >= 2:
        sweep_csv = sys.argv[1]
        if not os.path.isfile(sweep_csv):
            print(f"[plot_distance_sweep] ERROR: 找不到文件 {sweep_csv}", file=sys.stderr)
            sys.exit(1)
    else:
        sweep_csv = find_latest_distance_sweep(outputs_dir)
        print(f"[plot_distance_sweep] 自动使用最新 sweep 文件：{sweep_csv}")

    df = pd.read_csv(sweep_csv)
    required_cols = {"slo_ms", "task_num", "scheduler"} | set(METRICS.keys())
    missing = required_cols - set(df.columns)
    if missing:
        print(f"[plot_distance_sweep] ERROR: CSV 缺少列：{missing}", file=sys.stderr)
        sys.exit(1)

    for col in ["slo_ms", "task_num"] + list(METRICS.keys()):
        df[col] = pd.to_numeric(df[col], errors="coerce")

    task_nums  = sorted(df["task_num"].dropna().unique())
    slo_values = sorted(df["slo_ms"].dropna().unique())
    schedulers = sorted(df["scheduler"].unique())

    print(f"[plot_distance_sweep] 任务数：{[int(t) for t in task_nums]}")
    print(f"[plot_distance_sweep] SLO 值：{[int(s) for s in slo_values]}")
    print(f"[plot_distance_sweep] 调度器：{schedulers}")

    results_base = os.path.normpath(os.path.join(script_dir, "..", "results"))
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    out_dir = os.path.join(results_base, f"{ts}_distance")
    os.makedirs(out_dir, exist_ok=True)
    print(f"[plot_distance_sweep] 输出目录：{out_dir}")

    total = len(task_nums) * len(METRICS)
    done = 0

    for task_num in task_nums:
        df_task = df[df["task_num"] == task_num]
        if df_task.empty:
            continue

        for metric, ylabel in METRICS.items():
            if df_task[metric].isna().all():
                continue

            filename = f"{int(task_num)}tasks_{metric}.png"
            out_path = os.path.join(out_dir, filename)

            plot_one(df_task, int(task_num), metric, ylabel, out_path)
            done += 1
            rel = os.path.relpath(out_path, os.path.join(script_dir, ".."))
            print(f"[plot_distance_sweep] [{done}/{total}] {rel}")

    print(f"\n[plot_distance_sweep] 完成！共生成 {done} 张图，保存在 {out_dir}")


if __name__ == "__main__":
    main()
