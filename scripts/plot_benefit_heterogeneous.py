#!/usr/bin/env python3
"""
scripts/plot_benefit_heterogeneous.py

绘制 CocoServe Phase-1 异构感知 ILP 消融图（Experiment C）。

读取 run_benefit_heterogeneous.sh 生成的 CSV，绘制：
  - 主图：分组条形图，X 轴 = SLO (ms)，Y 轴 = Goodput (req/s)
           三条柱：Clockwork / CocoServe-HerdILP / CocoServe
  - 副图：Success Rate (%) 随 SLO 变化的折线图

用法：
  python3 scripts/plot_benefit_heterogeneous.py <csv_path> [--output OUTPUT_PNG]

依赖：matplotlib
"""

import argparse
import csv
import os
import sys

_repo_root = os.path.normpath(os.path.join(os.path.dirname(__file__), ".."))
_pylib = os.path.join(_repo_root, ".pylib")
if os.path.isdir(_pylib) and _pylib not in sys.path:
    sys.path.insert(0, _pylib)

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np


SCHED_ORDER = ["Clockwork", "CocoServe-HerdILP", "CocoServe"]
SCHED_LABELS = {
    "Clockwork":         "Clockwork (EDF baseline)",
    "CocoServe-HerdILP": "CocoServe-HerdILP\n(SHEPHERD control plane)",
    "CocoServe":         "CocoServe\n(Distance ILP, hetero-aware)",
}
SCHED_COLORS = {
    "Clockwork":         "#f0a500",
    "CocoServe-HerdILP": "#8b5cf6",
    "CocoServe":         "#2563eb",
}
SCHED_MARKERS = {
    "Clockwork":         "v",
    "CocoServe-HerdILP": "D",
    "CocoServe":         "o",
}
SCHED_LINESTYLES = {
    "Clockwork":         "--",
    "CocoServe-HerdILP": ":",
    "CocoServe":         "-",
}


def load_csv(path: str):
    rows = []
    with open(path, newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            rows.append(row)
    return rows


def collect(rows):
    data: dict = {}
    slo_set: set = set()
    for row in rows:
        slo = int(row["slo_ms"])
        sched = row["scheduler"].strip()
        slo_set.add(slo)
        data.setdefault(slo, {})[sched] = {
            "goodput_rps": float(row.get("goodput_rps", 0) or 0),
            "goodput_pct": float(row.get("goodput_pct", 0) or 0),
            "avg_util":    float(row.get("avg_utilization_pct", 0) or 0),
        }
    return sorted(slo_set), data


def plot(slo_list, data, output_path: str, csv_path: str) -> None:
    scheds = [s for s in SCHED_ORDER
              if any(s in data.get(sl, {}) for sl in slo_list)]
    if not scheds:
        print("[plot_benefit_heterogeneous] No matching scheduler data found.")
        return

    n_slo = len(slo_list)
    n_sched = len(scheds)
    bar_w = 0.75 / n_sched
    x = np.arange(n_slo)

    fig, (ax_main, ax_rate) = plt.subplots(
        1, 2, figsize=(11, 4.5),
        gridspec_kw={"width_ratios": [3, 2]})
    fig.suptitle(
        "Benefits of CocoServe Heterogeneous-Aware Control Plane\n"
        r"(Phase 1: Distance ILP vs HERD ILP  —  3×mlu100 + 2×mlu270)",
        fontsize=12, fontweight="bold", y=1.01)

    # ── 主图：Goodput (req/s) vs SLO ────────────────────────────────────────
    for i, sched in enumerate(scheds):
        ys = [data.get(sl, {}).get(sched, {}).get("goodput_rps", 0) for sl in slo_list]
        offset = (i - (n_sched - 1) / 2) * bar_w
        bars = ax_main.bar(
            x + offset, ys, bar_w * 0.92,
            label=SCHED_LABELS.get(sched, sched),
            color=SCHED_COLORS.get(sched, "#888"),
            zorder=3,
        )
        for bar, val in zip(bars, ys):
            if val > 0:
                ax_main.text(
                    bar.get_x() + bar.get_width() / 2, val + max(ys) * 0.01,
                    f"{val:.0f}", ha="center", va="bottom", fontsize=6.5, rotation=90)

    ax_main.set_xlabel("SLO (ms)", fontsize=11)
    ax_main.set_ylabel("Goodput (req/s)", fontsize=11)
    ax_main.set_title("(a) Goodput vs SLO", fontsize=11)
    ax_main.set_xticks(x)
    ax_main.set_xticklabels([str(sl) for sl in slo_list])
    ax_main.yaxis.grid(True, linestyle="--", alpha=0.5, zorder=0)
    ax_main.set_axisbelow(True)
    ax_main.legend(loc="upper left", fontsize=8, framealpha=0.85)

    # 标注中等 SLO 下 CocoServe vs CocoServe-HerdILP 倍率
    mid_sl = slo_list[len(slo_list) // 2]
    herd_val = data.get(mid_sl, {}).get("CocoServe-HerdILP", {}).get("goodput_rps", 0)
    dist_val = data.get(mid_sl, {}).get("CocoServe", {}).get("goodput_rps", 0)
    if herd_val > 0 and dist_val > 0:
        ratio = dist_val / herd_val
        ax_main.annotate(
            f"{ratio:.1f}× vs HerdILP\n@ SLO={mid_sl}ms",
            xy=(slo_list.index(mid_sl), dist_val),
            xytext=(slo_list.index(mid_sl) + 0.5, dist_val * 1.1),
            fontsize=8, color="#2563eb", fontweight="bold",
            arrowprops=dict(arrowstyle="->", color="#2563eb", lw=1.2),
        )

    # ── 副图：Success Rate (%) vs SLO ───────────────────────────────────────
    for sched in scheds:
        ys = [data.get(sl, {}).get(sched, {}).get("goodput_pct", 0) for sl in slo_list]
        ax_rate.plot(
            slo_list, ys,
            marker=SCHED_MARKERS.get(sched, "o"),
            markersize=6,
            linewidth=1.8,
            color=SCHED_COLORS.get(sched, "#888"),
            linestyle=SCHED_LINESTYLES.get(sched, "-"),
            label=SCHED_LABELS.get(sched, sched),
        )

    ax_rate.set_xlabel("SLO (ms)", fontsize=11)
    ax_rate.set_ylabel("Success Rate (%)", fontsize=11)
    ax_rate.set_title("(b) Success Rate vs SLO", fontsize=11)
    ax_rate.yaxis.grid(True, linestyle="--", alpha=0.5)
    ax_rate.set_ylim(0, 105)
    ax_rate.set_xticks(slo_list)
    ax_rate.tick_params(axis="x", labelsize=9)
    ax_rate.legend(loc="lower right", fontsize=8, framealpha=0.85)

    fig.text(0.01, -0.03,
             f"Source: {os.path.basename(csv_path)}",
             fontsize=7, color="gray")

    fig.tight_layout()
    os.makedirs(os.path.dirname(output_path), exist_ok=True)
    fig.savefig(output_path, dpi=150, bbox_inches="tight")
    print(f"[plot_benefit_heterogeneous] Saved: {output_path}")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Plot Experiment C: heterogeneous ILP ablation")
    parser.add_argument("csv", help="Path to benefit_heterogeneous_*.csv")
    parser.add_argument("--output", default="",
                        help="Output PNG path (default: auto under outputs/benefit_heterogeneous/plot/)")
    args = parser.parse_args()

    if not os.path.isfile(args.csv):
        print(f"[plot_benefit_heterogeneous] ERROR: file not found: {args.csv}",
              file=sys.stderr)
        sys.exit(1)

    if args.output:
        out_path = args.output
    else:
        base = os.path.splitext(os.path.basename(args.csv))[0]
        out_dir = os.path.join(_repo_root, "outputs", "benefit_heterogeneous", "plot")
        out_path = os.path.join(out_dir, f"{base}.png")

    rows = load_csv(args.csv)
    if not rows:
        print("[plot_benefit_heterogeneous] ERROR: CSV is empty.", file=sys.stderr)
        sys.exit(1)

    slo_list, data = collect(rows)
    print(f"[plot_benefit_heterogeneous] SLOs: {slo_list}  "
          f"Schedulers: {sorted({s for sl in slo_list for s in data.get(sl, {})})}")
    plot(slo_list, data, out_path, args.csv)


if __name__ == "__main__":
    main()
