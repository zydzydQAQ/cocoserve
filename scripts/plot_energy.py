#!/usr/bin/env python3
"""
scripts/plot_energy.py

读取 run_energy_benchmark.sh 生成的汇总 CSV，计算归一化平均功率
（以 CocoServe 为基准 = 1.0），分别对 Poisson 和 MMPP 流量绘单面板图。

对齐 μ-serve 论文 Fig 7(a)：
  归一化单请求能耗（Normalized Energy per Request，CocoServe = 1）vs 负载等级
  指标 = energy_J / success_count，值越低表示能效越高

横轴：负载等级（rate_label，按任务数排序）
用法：
    python scripts/plot_energy.py <energy_summary.csv> <output_dir>

输出（写到 <output_dir>/）：
    energy_<YYYYMMDD>_normalized_poisson.csv
    energy_<YYYYMMDD>_normalized_poisson.png
    energy_<YYYYMMDD>_normalized_mmpp.csv
    energy_<YYYYMMDD>_normalized_mmpp.png
"""

import sys
import os
from datetime import date

import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

# ── 常量 ──────────────────────────────────────────────────────────────────────

SCHEDULERS = ["Clockwork", "Proteus", "Shepherd", "CocoServe"]
COLORS     = ["#1f77b4", "#ff7f0e", "#2ca02c", "#d62728"]
MARKERS    = ["o", "s", "^", "D"]
LINESTYLES = ["-", "--", "-.", ":"]

BASELINE = "CocoServe"


# ── 辅助 ──────────────────────────────────────────────────────────────────────

def rate_order(df: pd.DataFrame) -> list:
    """按 csv_total_tasks 数值大小排列 rate_label，确保 x 轴从低到高。"""
    ref = (
        df[["rate_label", "csv_total_tasks"]]
        .drop_duplicates("rate_label")
        .sort_values("csv_total_tasks")
    )
    return ref["rate_label"].tolist()


def normalize_energy_per_req(df: pd.DataFrame) -> pd.DataFrame:
    """
    对每个 (traffic_type, rate_label) 分组，将各调度器的单请求能耗
    （energy_J / success_count）除以 CocoServe 的同一指标，得到归一化能效比。
    CocoServe = 1.0；值越低表示单位成功请求消耗的能量越少，即效率越高。

    使用 energy_J / success_count 而非 avg_power_W 的原因：
    - avg_power_W 不反映实际完成了多少请求；两个调度器功率相近但吞吐量可能
      相差数倍，单位请求能耗才是真正的能效指标。
    - 对齐 μ-serve Fig 7(a) 的能效比（energy per successful request）语义。
    """
    df = df.copy()
    df["energy_per_req_J"] = df.apply(
        lambda r: r["energy_J"] / r["success_count"]
                  if r["success_count"] > 0 else float("nan"),
        axis=1,
    )
    baseline = (
        df[df["scheduler"] == BASELINE][
            ["traffic_type", "rate_label", "energy_per_req_J"]
        ].rename(columns={"energy_per_req_J": "baseline_epr"})
    )
    merged = df.merge(baseline, on=["traffic_type", "rate_label"], how="left")
    merged["normalized_epr"] = merged.apply(
        lambda r: r["energy_per_req_J"] / r["baseline_epr"]
                  if r["baseline_epr"] > 0 else float("nan"),
        axis=1,
    )
    return merged


def savefig(fig, path: str) -> None:
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)
    print(f"  [plot]  {path}")


# ── 绘图 ──────────────────────────────────────────────────────────────────────

def plot_normalized(df_traffic: pd.DataFrame,
                    rate_labels: list,
                    traffic_type: str,
                    prefix: str,
                    out_dir: str) -> None:
    """
    绘制归一化单请求能耗单面板图并保存 CSV。
    对齐 μ-serve Fig 7(a)：energy per successful request vs request rate。

    df_traffic : 已归一化的单一 traffic_type 子集
    rate_labels: x 轴顺序
    traffic_type: 'poisson' 或 'mmpp'
    prefix     : 文件名前缀（含日期）
    out_dir    : 输出目录
    """
    # ---- CSV（归一化单请求能耗） ----
    pivot_p = (
        df_traffic.pivot_table(
            index="rate_label",
            columns="scheduler",
            values="normalized_epr",
            aggfunc="mean",
        )
        .reindex(rate_labels)
        .reindex(columns=SCHEDULERS)
        .reset_index()
    )
    pivot_p.columns.name = None
    pivot_p.columns = [
        "rate_label" if c == "rate_label" else f"{c}_normalized_epr"
        for c in pivot_p.columns
    ]

    csv_path = os.path.join(out_dir, f"{prefix}_normalized_{traffic_type}.csv")
    pivot_p.to_csv(csv_path, index=False)
    print(f"  [csv]   {csv_path}")

    # ---- PNG（单面板，对齐 μ-serve Fig 7(a)）----
    fig, ax = plt.subplots(1, 1, figsize=(8, 5))

    x = list(range(len(rate_labels)))

    for sched, color, marker, ls in zip(SCHEDULERS, COLORS, MARKERS, LINESTYLES):
        sub = (
            df_traffic[df_traffic["scheduler"] == sched]
            .set_index("rate_label")
            .reindex(rate_labels)
        )
        y = sub["normalized_epr"].tolist()
        lw = 2.5 if sched == BASELINE else 1.8
        ax.plot(x, y, label=sched,
                color=color, marker=marker, linestyle=ls,
                linewidth=lw, markersize=7)

    ax.axhline(y=1.0, color="gray", linestyle="--", linewidth=1.0, alpha=0.7)
    ax.set_xticks(x)
    ax.set_xticklabels(rate_labels, fontsize=11)
    ax.set_xlabel("Load (request rate)", fontsize=12)
    ax.set_ylabel("Normalized Energy per Request\n(CocoServe = 1)", fontsize=12)
    ax.set_title(f"Energy Efficiency — {traffic_type.upper()}", fontsize=13)
    ax.legend(fontsize=9, loc="best")
    ax.grid(axis="y", linestyle="--", alpha=0.4)
    ax.set_ylim(bottom=0)

    fig.tight_layout()
    png_path = os.path.join(out_dir, f"{prefix}_normalized_{traffic_type}.png")
    savefig(fig, png_path)


# ── 入口 ──────────────────────────────────────────────────────────────────────

def main():
    if len(sys.argv) < 3:
        print("Usage: plot_energy.py <energy_summary.csv> <output_dir>", file=sys.stderr)
        sys.exit(1)

    csv_path = sys.argv[1]
    out_dir  = sys.argv[2]
    os.makedirs(out_dir, exist_ok=True)

    # ---- 读取汇总 CSV ----
    df = pd.read_csv(csv_path)

    required = {"traffic_type", "rate_label", "scheduler", "csv_total_tasks",
                "energy_J", "success_count"}
    missing = required - set(df.columns)
    if missing:
        print(f"ERROR: summary CSV missing columns: {missing}", file=sys.stderr)
        sys.exit(1)

    df["energy_J"] = pd.to_numeric(df["energy_J"], errors="coerce").fillna(0.0)
    df["success_count"] = pd.to_numeric(df["success_count"], errors="coerce").fillna(0)
    df["csv_total_tasks"] = pd.to_numeric(
        df["csv_total_tasks"], errors="coerce").fillna(0)

    # ---- 归一化 ----
    df = normalize_energy_per_req(df)

    today = date.today().strftime("%Y%m%d")
    prefix = f"energy_{today}"

    # ---- 按 traffic_type 分别绘图 ----
    for traffic_type in ["poisson", "mmpp"]:
        sub = df[df["traffic_type"] == traffic_type]
        if sub.empty:
            print(f"  [warn]  no data for traffic_type={traffic_type}, skipping")
            continue
        rl = rate_order(sub)
        plot_normalized(sub, rl, traffic_type, prefix, out_dir)

    print("")
    print(f"  能耗图表已写入: {out_dir}")


if __name__ == "__main__":
    main()
