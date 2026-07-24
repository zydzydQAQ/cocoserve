#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
scripts/plot_slo_sweep.py

Read a slo_sweep_*.csv produced by run_slo_sweep.sh and generate two
publication-quality figures:

  Figure A — Line chart (Figure-22 style)
      X: SLO expressed as multiples of a baseline S (default 250 ms)
      Y: Goodput (req/s)
      Subplots: Poisson (MAF-stable)  |  MMPP (MAF-bursty)
      Series: one line per scheduler

  Figure B — Grouped bar chart (Figure-9 style)
      X: SLO values in ms, decreasing left-to-right (tight SLO at right)
      Y: Goodput (req/s)
      Subplots: Poisson (MAF-stable)  |  MMPP (MAF-bursty)
      Bars: one bar group per SLO, one bar per scheduler

Usage:
    python3 scripts/plot_slo_sweep.py [slo_sweep_csv_path]

    If the CSV path is omitted, the latest outputs/slo_sweep_*.csv is used.

Output (written to outputs/slo_sweep/plot/):
    slo_goodput_line_<YYYYMMDD>.{csv,png}
    slo_goodput_bar_<YYYYMMDD>.{csv,png}
"""

import argparse
import os
import sys
import glob
from datetime import date

import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as mpatches
import numpy as np

# ── style constants ────────────────────────────────────────────────────────────
SCHEDULERS = ["Clockwork", "Proteus", "Shepherd", "CocoServe"]

# Per-scheduler visual attributes (line chart)
LINE_STYLE = {
    "Clockwork": {"color": "#1f77b4", "marker": "o",  "linestyle": "-"},
    "Proteus":   {"color": "#ff7f0e", "marker": "s",  "linestyle": "--"},
    "Shepherd":  {"color": "#2ca02c", "marker": "^",  "linestyle": "-."},
    "CocoServe": {"color": "#d62728", "marker": "D",  "linestyle": ":"},
}

# Per-scheduler bar attributes (bar chart)
BAR_STYLE = {
    "Clockwork": {"color": "#aec6e8", "hatch": "///",  "edgecolor": "#1f77b4"},
    "Proteus":   {"color": "#ffbb78", "hatch": "xxx",  "edgecolor": "#ff7f0e"},
    "Shepherd":  {"color": "#98df8a", "hatch": "...",  "edgecolor": "#2ca02c"},
    "CocoServe": {"color": "#ff9896", "hatch": "\\\\\\", "edgecolor": "#d62728"},
}

# Traffic-mode labels and column values
MODES = [("Poisson", "MAF-stable"), ("MMPP", "MAF-bursty")]

# Baseline SLO for x-axis normalization (Figure-22 x-labels: 0.2S, 0.4S…)
BASELINE_S_MS = 250

# ── helpers ───────────────────────────────────────────────────────────────────

def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Plot SLO sweep goodput and executed-request latency."
    )
    parser.add_argument(
        "sweep_csv",
        nargs="?",
        help="slo_sweep CSV path; defaults to the latest executed-latency sweep",
    )
    parser.add_argument(
        "--out-dir",
        default=None,
        help="output directory; defaults to <sweep_csv_dir>/plot",
    )
    return parser.parse_args()


def find_latest_sweep() -> str:
    script_dir = os.path.dirname(os.path.abspath(__file__))
    outputs_dir = os.path.normpath(os.path.join(script_dir, "..", "outputs"))
    files = sorted(
        glob.glob(
            os.path.join(
                outputs_dir,
                "slo_sweep_executed_latency",
                "slo_sweep_executed_latency_*.csv",
            )
        ),
        reverse=True,
    )
    if not files:
        files = sorted(glob.glob(os.path.join(outputs_dir, "slo_sweep_*.csv")), reverse=True)
    if not files:
        raise FileNotFoundError(
            f"No SLO sweep CSV found in {outputs_dir}.\n"
            "Run ./scripts/run_slo_sweep.sh first."
        )
    return files[0]


def load_csv(path: str) -> pd.DataFrame:
    df = pd.read_csv(path)
    # Normalise column name for traffic mode (send_method may be int or string)
    if "send_method" not in df.columns:
        raise ValueError("CSV missing 'send_method' column.")
    df["send_method"] = df["send_method"].astype(str).str.strip()
    # Map numeric send_method to name if needed
    df["send_method"] = df["send_method"].replace({"2": "Poisson", "3": "MMPP"})
    # Coerce numeric columns
    for col in [
        "slo_ms",
        "total_tasks",
        "success_count",
        "executed_count",
        "executed_slo_miss_count",
        "rejected_count",
        "missing_count",
        "throughput_rps",
        "goodput_pct",
        "latency_p50_ms",
        "latency_p95_ms",
        "latency_p99_ms",
        "latency_avg_ms",
        "success_latency_p50_ms",
        "success_latency_p95_ms",
        "success_latency_p99_ms",
        "success_latency_avg_ms",
        "avg_utilization_pct",
    ]:
        if col in df.columns:
            df[col] = pd.to_numeric(df[col], errors="coerce")
    return df


def slo_label(slo_ms: float, baseline: float = BASELINE_S_MS) -> str:
    ratio = slo_ms / baseline
    # Format nicely: "0.2S", "1.0S", "4.0S" etc.
    if ratio == int(ratio):
        return f"{int(ratio)}S"
    return f"{ratio:.1f}S"


def savefig(fig: plt.Figure, path: str) -> None:
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)
    print(f"  [plot]  {path}")


# ── Figure A — line chart ─────────────────────────────────────────────────────

def make_line_csv(df: pd.DataFrame, out_dir: str, today: str) -> str:
    """Pivot to: slo_ms | slo_label | mode | Clockwork_rps | … | CocoServe_rps"""
    rows = []
    for mode_key, _ in MODES:
        sub = df[df["send_method"] == mode_key]
        for slo in sorted(sub["slo_ms"].dropna().unique()):
            row = {
                "slo_ms":    int(slo),
                "slo_label": slo_label(slo),
                "mode":      mode_key,
            }
            for sched in SCHEDULERS:
                val = sub[(sub["slo_ms"] == slo) & (sub["scheduler"] == sched)][
                    "throughput_rps"
                ].mean()
                row[f"{sched}_rps"] = round(val, 2) if not np.isnan(val) else 0.0
            rows.append(row)

    out_df = pd.DataFrame(rows)
    path = os.path.join(out_dir, f"slo_goodput_line_{today}.csv")
    out_df.to_csv(path, index=False)
    print(f"  [csv]   {path}")
    return path


def make_line_figure(df: pd.DataFrame, out_dir: str, today: str) -> None:
    fig, axes = plt.subplots(1, 2, figsize=(13, 5), sharey=True)

    for ax, (mode_key, mode_label) in zip(axes, MODES):
        sub = df[df["send_method"] == mode_key]
        slos = sorted(sub["slo_ms"].dropna().unique())
        x_labels = [slo_label(s) for s in slos]

        for sched in SCHEDULERS:
            st = LINE_STYLE[sched]
            vals = [
                sub[(sub["slo_ms"] == s) & (sub["scheduler"] == sched)][
                    "throughput_rps"
                ].mean()
                for s in slos
            ]
            ax.plot(
                x_labels, vals,
                label=sched,
                color=st["color"],
                marker=st["marker"],
                linestyle=st["linestyle"],
                linewidth=1.8,
                markersize=6,
            )

        ax.set_xlabel("SLO", fontsize=12)
        ax.set_ylabel("Goodput (req/s)", fontsize=12)
        ax.set_title(f"({chr(96 + list(zip(*MODES))[0].index(mode_key) + 1)}) {mode_label}",
                     fontsize=12, fontweight="bold")
        ax.legend(fontsize=9, loc="upper left")
        ax.grid(True, linestyle="--", alpha=0.4)
        ax.tick_params(axis="x", rotation=30)

    # Recompute title letters correctly
    for i, (ax, (mode_key, mode_label)) in enumerate(zip(axes, MODES)):
        ax.set_title(f"({'ab'[i]}) {mode_label}", fontsize=12, fontweight="bold")

    fig.suptitle("Goodput vs. SLO", fontsize=14, fontweight="bold", y=1.02)
    fig.tight_layout()
    path = os.path.join(out_dir, f"slo_goodput_line_{today}.png")
    savefig(fig, path)


# ── Figure B — grouped bar chart ──────────────────────────────────────────────

def make_bar_csv(df: pd.DataFrame, out_dir: str, today: str) -> str:
    """Pivot to: slo_ms | mode | Clockwork_rps | … | CocoServe_rps"""
    rows = []
    for mode_key, _ in MODES:
        sub = df[df["send_method"] == mode_key]
        for slo in sorted(sub["slo_ms"].dropna().unique(), reverse=True):
            row = {
                "slo_ms": int(slo),
                "mode":   mode_key,
            }
            for sched in SCHEDULERS:
                val = sub[(sub["slo_ms"] == slo) & (sub["scheduler"] == sched)][
                    "throughput_rps"
                ].mean()
                row[f"{sched}_rps"] = round(val, 2) if not np.isnan(val) else 0.0
            rows.append(row)

    out_df = pd.DataFrame(rows)
    path = os.path.join(out_dir, f"slo_goodput_bar_{today}.csv")
    out_df.to_csv(path, index=False)
    print(f"  [csv]   {path}")
    return path


def make_bar_figure(df: pd.DataFrame, out_dir: str, today: str) -> None:
    fig, axes = plt.subplots(1, 2, figsize=(13, 5), sharey=True)

    n_scheds = len(SCHEDULERS)
    bar_width = 0.18
    group_gap = 0.08  # extra gap between SLO groups

    for ax, (mode_key, mode_label) in zip(axes, MODES):
        sub = df[df["send_method"] == mode_key]
        # Show SLOs from large→small (tight SLOs toward right, matching Figure 9)
        slos = sorted(sub["slo_ms"].dropna().unique(), reverse=True)
        n_groups = len(slos)

        # Group centre positions
        group_width = n_scheds * bar_width + group_gap
        group_centres = np.arange(n_groups) * group_width

        for si, sched in enumerate(SCHEDULERS):
            bst = BAR_STYLE[sched]
            offsets = group_centres + (si - n_scheds / 2 + 0.5) * bar_width
            vals = [
                sub[(sub["slo_ms"] == s) & (sub["scheduler"] == sched)][
                    "throughput_rps"
                ].mean()
                for s in slos
            ]
            vals = [v if not np.isnan(v) else 0.0 for v in vals]
            ax.bar(
                offsets, vals,
                width=bar_width,
                label=sched,
                color=bst["color"],
                hatch=bst["hatch"],
                edgecolor=bst["edgecolor"],
                linewidth=0.8,
            )

        ax.set_xticks(group_centres)
        ax.set_xticklabels([f"{int(s)} ms" for s in slos], fontsize=10)
        ax.set_xlabel("SLO (ms)", fontsize=12)
        ax.set_ylabel("Goodput (req/s)", fontsize=12)
        ax.legend(fontsize=9, loc="upper right")
        ax.grid(True, axis="y", linestyle="--", alpha=0.4)

    for i, (ax, (mode_key, mode_label)) in enumerate(zip(axes, MODES)):
        ax.set_title(f"({'ab'[i]}) {mode_label}", fontsize=12, fontweight="bold")

    fig.suptitle("Goodput with Varying Request SLOs", fontsize=14,
                 fontweight="bold", y=1.02)
    fig.tight_layout()
    path = os.path.join(out_dir, f"slo_goodput_bar_{today}.png")
    savefig(fig, path)


# ── entry point ───────────────────────────────────────────────────────────────

LATENCY_METRICS = [
    ("latency_p95_ms", "P95"),
    ("latency_p99_ms", "P99"),
]


def make_latency_csv(df: pd.DataFrame, out_dir: str, today: str) -> str:
    """Long-form table for executed-request latency plots."""
    rows = []
    for mode_key, mode_label in MODES:
        sub = df[df["send_method"] == mode_key]
        for slo in sorted(sub["slo_ms"].dropna().unique()):
            for sched in SCHEDULERS:
                sched_rows = sub[(sub["slo_ms"] == slo) & (sub["scheduler"] == sched)]
                if sched_rows.empty:
                    continue
                base = {
                    "slo_ms": int(slo),
                    "slo_label": slo_label(slo),
                    "mode": mode_key,
                    "mode_label": mode_label,
                    "scheduler": sched,
                    "executed_count": sched_rows["executed_count"].mean()
                    if "executed_count" in sched_rows else np.nan,
                    "executed_slo_miss_count": sched_rows["executed_slo_miss_count"].mean()
                    if "executed_slo_miss_count" in sched_rows else np.nan,
                    "rejected_count": sched_rows["rejected_count"].mean()
                    if "rejected_count" in sched_rows else np.nan,
                    "missing_count": sched_rows["missing_count"].mean()
                    if "missing_count" in sched_rows else np.nan,
                }
                for col, label in LATENCY_METRICS:
                    val = sched_rows[col].mean() if col in sched_rows else np.nan
                    rows.append(
                        {
                            **base,
                            "latency_metric": label,
                            "latency_ms": round(val, 3) if not np.isnan(val) else np.nan,
                        }
                    )

    out_df = pd.DataFrame(rows)
    path = os.path.join(out_dir, f"slo_executed_latency_p95_p99_{today}.csv")
    out_df.to_csv(path, index=False)
    print(f"  [csv]   {path}")
    return path


def make_latency_figure(df: pd.DataFrame, out_dir: str, today: str) -> None:
    missing = [col for col, _ in LATENCY_METRICS if col not in df.columns]
    if missing:
        print(f"  [skip] latency figure missing columns: {missing}")
        return

    fig, axes = plt.subplots(
        len(LATENCY_METRICS),
        len(MODES),
        figsize=(11.5, 6.6),
        sharex="col",
        squeeze=False,
    )

    for row_idx, (metric_col, metric_label) in enumerate(LATENCY_METRICS):
        for col_idx, (mode_key, mode_label) in enumerate(MODES):
            ax = axes[row_idx][col_idx]
            sub = df[df["send_method"] == mode_key]
            slos = sorted(sub["slo_ms"].dropna().unique())

            for sched in SCHEDULERS:
                st = LINE_STYLE[sched]
                vals = [
                    sub[(sub["slo_ms"] == s) & (sub["scheduler"] == sched)][
                        metric_col
                    ].mean()
                    for s in slos
                ]
                ax.plot(
                    slos,
                    vals,
                    label=sched,
                    color=st["color"],
                    marker=st["marker"],
                    linestyle=st["linestyle"],
                    linewidth=1.8,
                    markersize=5,
                )

            panel_idx = row_idx * len(MODES) + col_idx
            panel = chr(ord("a") + panel_idx)
            ax.set_title(
                f"({panel}) {mode_label} {metric_label}",
                fontsize=12,
                fontweight="bold",
            )
            ax.set_ylabel("Percentile Latency (ms)", fontsize=11)
            ax.grid(True, linestyle="--", alpha=0.4)
            ax.set_xticks(slos)
            ax.tick_params(axis="x", rotation=25)
            if row_idx == len(LATENCY_METRICS) - 1:
                ax.set_xlabel("SLO (ms)", fontsize=12)

    fig.suptitle(
        "Latency Percentiles vs. SLO",
        fontsize=14,
        fontweight="bold",
        y=1.02,
    )
    handles, labels = axes[0][0].get_legend_handles_labels()
    fig.legend(
        handles,
        labels,
        loc="upper center",
        bbox_to_anchor=(0.5, 0.98),
        ncol=len(SCHEDULERS),
        fontsize=9,
        frameon=False,
    )
    fig.text(
        0.5,
        -0.01,
        "Latency includes executed SLO misses; rejected and missing requests are counted separately.",
        ha="center",
        fontsize=9,
    )
    fig.tight_layout(rect=[0, 0.04, 1, 0.91])
    path = os.path.join(out_dir, f"slo_executed_latency_p95_p99_{today}.png")
    savefig(fig, path)


def main() -> None:
    args = parse_args()
    if args.sweep_csv:
        sweep_csv = args.sweep_csv
        if not os.path.isfile(sweep_csv):
            print(f"[plot_slo_sweep] ERROR: file not found: {sweep_csv}", file=sys.stderr)
            sys.exit(1)
    else:
        sweep_csv = find_latest_sweep()
        print(f"[plot_slo_sweep] Using latest sweep: {sweep_csv}")

    df = load_csv(sweep_csv)

    # Validate required columns
    required = {"slo_ms", "send_method", "scheduler", "throughput_rps"}
    missing = required - set(df.columns)
    if missing:
        print(f"[plot_slo_sweep] ERROR: CSV missing columns: {missing}", file=sys.stderr)
        sys.exit(1)

    available_modes   = df["send_method"].unique().tolist()
    available_slos    = sorted(df["slo_ms"].dropna().unique().tolist())
    available_scheds  = df["scheduler"].unique().tolist()

    print(f"[plot_slo_sweep] Traffic modes : {available_modes}")
    print(f"[plot_slo_sweep] SLO values    : {[int(s) for s in available_slos]} ms")
    print(f"[plot_slo_sweep] Schedulers    : {sorted(available_scheds)}")

    if args.out_dir:
        out_dir = os.path.normpath(args.out_dir)
    else:
        out_dir = os.path.join(os.path.dirname(os.path.abspath(sweep_csv)), "plot")
    os.makedirs(out_dir, exist_ok=True)
    print(f"[plot_slo_sweep] Output dir    : {out_dir}\n")

    today = date.today().strftime("%Y%m%d")

    print("=== Figure A: Line chart (Goodput vs SLO) ===")
    make_line_csv(df, out_dir, today)
    make_line_figure(df, out_dir, today)

    print("\n=== Figure B: Bar chart (Goodput with varying SLOs) ===")
    make_bar_csv(df, out_dir, today)
    make_bar_figure(df, out_dir, today)

    print("\n=== Figure C: Executed-request tail latency vs SLO ===")
    make_latency_csv(df, out_dir, today)
    make_latency_figure(df, out_dir, today)

    print(f"\n[plot_slo_sweep] Done. Figures saved to {out_dir}")


if __name__ == "__main__":
    main()
