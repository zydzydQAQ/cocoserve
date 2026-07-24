#!/usr/bin/env python3
"""
scripts/plot_goodput_utilization.py

Read one or two trace summary CSVs (trace_mmpp_*.csv / trace_poisson_*.csv)
produced by run_trace_benchmark_*.sh and generate goodput + utilization
comparison CSVs and plots.

Usage:
    python scripts/plot_goodput_utilization.py <trace_mmpp.csv> <trace_poisson.csv>
    python scripts/plot_goodput_utilization.py <trace_mmpp.csv>   # single file also OK

Output (written to <dir_of_first_input>/plot/):
  Per input file two CSVs and two PNG plots:
    comparison_<YYYYMMDD>_<mmpp|poisson>_tasknum_vs_successcount.{csv,png}
    comparison_<YYYYMMDD>_<mmpp|poisson>_tasknum_vs_utilization.{csv,png}
"""

import sys
import os
from datetime import date

import pandas as pd
import matplotlib
matplotlib.use("Agg")  # non-interactive backend (no display required)
import matplotlib.pyplot as plt

# ── constants ──────────────────────────────────────────────────────────────
SCHEDULERS = ["Clockwork", "Proteus", "Shepherd", "CocoServe"]
COLORS     = ["#1f77b4", "#ff7f0e", "#2ca02c", "#d62728"]
MARKERS    = ["o", "s", "^", "D"]


# ── helpers ────────────────────────────────────────────────────────────────

def _detect_type(csv_path: str) -> str:
    """Infer 'mmpp' or 'poisson' from the filename."""
    name = os.path.basename(csv_path).lower()
    if "mmpp" in name:
        return "mmpp"
    if "poisson" in name:
        return "poisson"
    return "trace"


def _rate_order(df: pd.DataFrame) -> list:
    """Return rate_labels sorted by their numeric csv_total_tasks value."""
    ref = (
        df[["rate_label", "csv_total_tasks"]]
        .drop_duplicates("rate_label")
        .sort_values("csv_total_tasks")
    )
    return ref["rate_label"].tolist()


def _savefig(fig, path: str) -> None:
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)
    print(f"  [plot]  {path}")


# ── CSV A + Plot A  (task_num vs success_count) ────────────────────────────

def _csv_a(df: pd.DataFrame, rate_labels: list, prefix: str, out_dir: str) -> None:
    pivot = (
        df.pivot_table(
            index="rate_label",
            columns="scheduler",
            values="success_count",
            aggfunc="mean",
        )
        .reindex(rate_labels)
        .reindex(columns=SCHEDULERS)
        .reset_index()
    )
    pivot.columns.name = None
    pivot = pivot.rename(columns={"rate_label": "task_num"})
    pivot.columns = [
        "task_num" if c == "task_num" else f"{c}_success_count"
        for c in pivot.columns
    ]
    path = os.path.join(out_dir, f"{prefix}_tasknum_vs_successcount.csv")
    pivot.to_csv(path, index=False)
    print(f"  [csv]   {path}")


def _plot_a(df: pd.DataFrame, rate_labels: list, prefix: str, out_dir: str) -> None:
    fig, ax = plt.subplots(figsize=(8, 5))
    for sched, color, marker in zip(SCHEDULERS, COLORS, MARKERS):
        sub = df[df["scheduler"] == sched].set_index("rate_label")
        vals = [sub.loc[r, "success_count"] if r in sub.index else float("nan")
                for r in rate_labels]
        ax.plot(rate_labels, vals, label=sched, color=color, marker=marker,
                linewidth=1.8, markersize=6)
    ax.set_xlabel("Task Volume (rate label)")
    ax.set_ylabel("Success Count")
    ax.set_title(f"Success Count vs Task Volume ({prefix.split('_')[2].upper()})")
    ax.legend()
    ax.grid(True, linestyle="--", alpha=0.5)
    _savefig(fig, os.path.join(out_dir, f"{prefix}_tasknum_vs_successcount.png"))


# ── CSV B + Plot B  (task_num vs utilization) ─────────────────────────────

def _csv_b(df: pd.DataFrame, rate_labels: list, prefix: str, out_dir: str) -> None:
    pivot = (
        df.pivot_table(
            index="rate_label",
            columns="scheduler",
            values="avg_utilization_pct",
            aggfunc="mean",
        )
        .reindex(rate_labels)
        .reindex(columns=SCHEDULERS)
        .reset_index()
    )
    pivot.columns.name = None
    pivot = pivot.rename(columns={"rate_label": "task_num"})
    pivot.columns = [
        "task_num" if c == "task_num" else f"{c}_utilization_pct"
        for c in pivot.columns
    ]
    path = os.path.join(out_dir, f"{prefix}_tasknum_vs_utilization.csv")
    pivot.to_csv(path, index=False)
    print(f"  [csv]   {path}")


def _plot_b(df: pd.DataFrame, rate_labels: list, prefix: str, out_dir: str) -> None:
    fig, ax = plt.subplots(figsize=(8, 5))
    for sched, color, marker in zip(SCHEDULERS, COLORS, MARKERS):
        sub = df[df["scheduler"] == sched].set_index("rate_label")
        vals = [sub.loc[r, "avg_utilization_pct"] if r in sub.index else float("nan")
                for r in rate_labels]
        ax.plot(rate_labels, vals, label=sched, color=color, marker=marker,
                linewidth=1.8, markersize=6)
    ax.set_xlabel("Task Volume (rate label)")
    ax.set_ylabel("Avg Worker Utilization (%)")
    ax.set_ylim(0, 105)
    ax.set_title(f"Worker Utilization vs Task Volume ({prefix.split('_')[2].upper()})")
    ax.legend()
    ax.grid(True, linestyle="--", alpha=0.5)
    _savefig(fig, os.path.join(out_dir, f"{prefix}_tasknum_vs_utilization.png"))


# ── main per-file processing ───────────────────────────────────────────────

def process(csv_path: str, out_dir: str, today: str) -> None:
    trace_type = _detect_type(csv_path)
    print(f"\n=== Processing {trace_type.upper()} : {csv_path} ===")

    df = pd.read_csv(csv_path)

    for col in ["csv_total_tasks", "success_count", "avg_utilization_pct"]:
        if col in df.columns:
            df[col] = pd.to_numeric(df[col], errors="coerce")

    df = df.sort_values(["csv_total_tasks", "scheduler"]).reset_index(drop=True)
    rate_labels = _rate_order(df)

    prefix = f"comparison_{today}_{trace_type}"

    _csv_a(df, rate_labels, prefix, out_dir)
    _plot_a(df, rate_labels, prefix, out_dir)

    _csv_b(df, rate_labels, prefix, out_dir)
    _plot_b(df, rate_labels, prefix, out_dir)


# ── entry point ────────────────────────────────────────────────────────────

def main() -> None:
    if len(sys.argv) < 2:
        print(
            "Usage: python scripts/plot_goodput_utilization.py "
            "<trace_mmpp.csv> [<trace_poisson.csv>]",
            file=sys.stderr,
        )
        sys.exit(1)

    input_paths = sys.argv[1:]

    first_abs = os.path.abspath(input_paths[0])
    out_dir = os.path.join(os.path.dirname(first_abs), "plot")
    os.makedirs(out_dir, exist_ok=True)
    print(f"Output directory: {out_dir}")

    today = date.today().strftime("%Y%m%d")

    for csv_path in input_paths:
        if not os.path.isfile(csv_path):
            print(f"[WARNING] File not found, skipping: {csv_path}", file=sys.stderr)
            continue
        process(csv_path, out_dir, today)

    print("\nDone.")


if __name__ == "__main__":
    main()
