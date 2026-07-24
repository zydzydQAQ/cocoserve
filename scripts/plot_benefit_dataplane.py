#!/usr/bin/env python3
"""
scripts/plot_benefit_dataplane.py

绘制 CocoServe Phase-2 数据平面组件优势分析图（Figure 11(a) 风格）。

读取 run_benefit_dataplane.sh 生成的 CSV，绘制：
  - 主图：分组条形图，X 轴 = SLO (ms)，Y 轴 = Goodput (req/s)
           每个 SLO 下并排显示 4 种调度器变体
  - 副图：成功率 (%) 随 SLO 变化趋势（折线）

用法：
  python3 scripts/plot_benefit_dataplane.py <csv_path> [--output OUTPUT_PNG]

依赖：matplotlib（已随项目打包在 .pylib/ 下）
"""

import argparse
import csv
import os
import sys

# ── 优先使用项目随附的 matplotlib ──────────────────────────────────────────
_repo_root = os.path.normpath(os.path.join(os.path.dirname(__file__), ".."))
_pylib = os.path.join(_repo_root, ".pylib")
if os.path.isdir(_pylib) and _pylib not in sys.path:
    sys.path.insert(0, _pylib)

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as mpatches
import numpy as np


# ── 固定显示顺序与样式 ────────────────────────────────────────────────────────
SCHED_ORDER = ["Clockwork", "CocoServe-NoNWC", "CocoServe-NoUrgency", "CocoServe"]
SCHED_LABELS = {
    "Clockwork":           "Clockwork\n(baseline)",
    "CocoServe-NoNWC":     "CocoServe\n-NoNWC",
    "CocoServe-NoUrgency": "CocoServe\n-NoUrgency",
    "CocoServe":           "CocoServe\n(full)",
}
SCHED_COLORS = {
    "Clockwork":           "#f0a500",   # amber
    "CocoServe-NoNWC":     "#e05c5c",   # red
    "CocoServe-NoUrgency": "#7fbfff",   # light blue
    "CocoServe":           "#2563eb",   # deep blue
}
SCHED_HATCHES = {
    "Clockwork":           "xx",
    "CocoServe-NoNWC":     "//",
    "CocoServe-NoUrgency": "..",
    "CocoServe":           "",
}


def load_csv(path: str):
    """Return list of dicts from the benefit_dataplane CSV."""
    rows = []
    with open(path, newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            rows.append(row)
    return rows


def collect(rows):
    """
    Returns:
      slo_values  : sorted list of int SLO values
      data        : dict[slo][scheduler] = {"goodput_rps": float, "goodput_pct": float}
    """
    data: dict = {}
    slo_set: set = set()
    for row in rows:
        slo = int(row["slo_ms"])
        sched = row["scheduler"].strip()
        slo_set.add(slo)
        data.setdefault(slo, {})[sched] = {
            "goodput_rps": float(row.get("goodput_rps", 0) or 0),
            "goodput_pct": float(row.get("goodput_pct", 0) or 0),
        }
    return sorted(slo_set, reverse=True), data  # loose→tight order for X axis


def plot(slo_values, data, output_path: str, csv_path: str) -> None:
    scheds = [s for s in SCHED_ORDER if any(s in data.get(slo, {}) for slo in slo_values)]
    if not scheds:
        print("[plot_benefit_dataplane] No matching scheduler data found in CSV.")
        return

    n_slos = len(slo_values)
    n_scheds = len(scheds)

    bar_width = 0.18
    group_gap = 0.05
    group_width = n_scheds * bar_width + group_gap
    x_centers = np.arange(n_slos) * group_width

    fig, (ax_main, ax_pct) = plt.subplots(
        1, 2, figsize=(10, 4.5),
        gridspec_kw={"width_ratios": [3, 2]})
    fig.suptitle("Benefits of CocoServe Data-Plane Components\n(Phase 2: NWC + Urgency-Weighted Scoring)",
                 fontsize=12, fontweight="bold", y=1.01)

    # ── 主图：分组条形图（goodput req/s）────────────────────────────────────
    for si, sched in enumerate(scheds):
        offsets = x_centers + (si - n_scheds / 2 + 0.5) * bar_width
        heights = [data.get(slo, {}).get(sched, {}).get("goodput_rps", 0)
                   for slo in slo_values]
        ax_main.bar(
            offsets, heights,
            width=bar_width * 0.9,
            color=SCHED_COLORS.get(sched, "#888888"),
            hatch=SCHED_HATCHES.get(sched, ""),
            edgecolor="white",
            linewidth=0.8,
            label=SCHED_LABELS.get(sched, sched),
            zorder=3,
        )

    ax_main.set_xticks(x_centers)
    ax_main.set_xticklabels([f"{s}ms" for s in slo_values], fontsize=10)
    ax_main.set_xlabel("SLO (ms)", fontsize=11)
    ax_main.set_ylabel("Goodput (req/s)", fontsize=11)
    ax_main.set_title("(a) Goodput vs SLO", fontsize=11)
    ax_main.yaxis.grid(True, linestyle="--", alpha=0.5, zorder=0)
    ax_main.set_axisbelow(True)
    ax_main.legend(loc="upper right", fontsize=8, framealpha=0.85)

    # 在每个组上方标注 CocoServe/Clockwork 倍率
    for xi, slo in enumerate(slo_values):
        cw = data.get(slo, {}).get("Clockwork", {}).get("goodput_rps", 0)
        cs = data.get(slo, {}).get("CocoServe", {}).get("goodput_rps", 0)
        if cw > 0 and cs > 0:
            ratio = cs / cw
            x_pos = x_centers[xi]
            y_top = max(data.get(slo, {}).get(s, {}).get("goodput_rps", 0) for s in scheds)
            ax_main.text(x_pos, y_top * 1.02, f"{ratio:.1f}×",
                         ha="center", va="bottom", fontsize=8,
                         color="#2563eb", fontweight="bold")

    # ── 副图：成功率折线图────────────────────────────────────────────────────
    for sched in scheds:
        pcts = [data.get(slo, {}).get(sched, {}).get("goodput_pct", 0)
                for slo in slo_values]
        ax_pct.plot(
            [f"{s}ms" for s in slo_values],
            pcts,
            marker="o",
            markersize=6,
            linewidth=1.8,
            color=SCHED_COLORS.get(sched, "#888888"),
            label=SCHED_LABELS.get(sched, sched).replace("\n", " "),
        )

    ax_pct.set_xlabel("SLO (ms)", fontsize=11)
    ax_pct.set_ylabel("Success Rate (%)", fontsize=11)
    ax_pct.set_title("(b) Success Rate vs SLO", fontsize=11)
    ax_pct.yaxis.grid(True, linestyle="--", alpha=0.5)
    ax_pct.set_ylim(0, 105)
    ax_pct.legend(loc="lower right", fontsize=8, framealpha=0.85)

    # 标注数据来源
    fig.text(0.01, -0.03,
             f"Source: {os.path.basename(csv_path)}",
             fontsize=7, color="gray")

    fig.tight_layout()
    os.makedirs(os.path.dirname(output_path), exist_ok=True)
    fig.savefig(output_path, dpi=150, bbox_inches="tight")
    print(f"[plot_benefit_dataplane] Saved: {output_path}")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Plot Phase-2 data-plane ablation (Figure 11(a) style)")
    parser.add_argument("csv", help="Path to benefit_dataplane_*.csv")
    parser.add_argument("--output", default="",
                        help="Output PNG path (default: auto under outputs/benefit_dataplane/plot/)")
    args = parser.parse_args()

    if not os.path.isfile(args.csv):
        print(f"[plot_benefit_dataplane] ERROR: file not found: {args.csv}", file=sys.stderr)
        sys.exit(1)

    if args.output:
        out_path = args.output
    else:
        base = os.path.splitext(os.path.basename(args.csv))[0]
        out_dir = os.path.join(_repo_root, "outputs", "benefit_dataplane", "plot")
        out_path = os.path.join(out_dir, f"{base}.png")

    rows = load_csv(args.csv)
    if not rows:
        print("[plot_benefit_dataplane] ERROR: CSV is empty.", file=sys.stderr)
        sys.exit(1)

    slo_values, data = collect(rows)
    print(f"[plot_benefit_dataplane] SLOs: {slo_values}  "
          f"Schedulers: {sorted({s for slo in slo_values for s in data.get(slo, {})})}")
    plot(slo_values, data, out_path, args.csv)


if __name__ == "__main__":
    main()
