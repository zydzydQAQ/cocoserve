#!/usr/bin/env python3
"""
scripts/plot_trace_comparison.py

Read one or two trace summary CSVs (trace_mmpp_*.csv / trace_poisson_*.csv)
produced by run_trace_benchmark_*.sh and generate comparison CSVs + plots.

Usage:
    python scripts/plot_trace_comparison.py <trace_mmpp.csv> <trace_poisson.csv>
    python scripts/plot_trace_comparison.py <trace_mmpp.csv>   # single file also OK

Output (written to <dir_of_first_input>/plot/):
  Per input file three CSVs and three PNG plots:
    comparison_<YYYYMMDD>_<mmpp|poisson>_tasknum_vs_successcount.{csv,png}
    comparison_<YYYYMMDD>_<mmpp|poisson>_tasknum_vs_utilization.{csv,png}
    comparison_<YYYYMMDD>_<mmpp|poisson>_latency_vs_cdf.{csv,png}
python scripts/plot_trace_comparison.py outputs/250/trace_mmpp_*.csv outputs/250/trace_poisson_*.csv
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
PERCENTILES = [25, 50, 75, 95, 99]
PCT_COLS    = [
    "latency_p25_ms",
    "latency_p50_ms",
    "latency_p75_ms",
    "latency_p95_ms",
    "latency_p99_ms",
]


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

def _csv_a(df: pd.DataFrame, rate_labels: list, prefix: str, out_dir: str) -> str:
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
    return path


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

def _csv_b(df: pd.DataFrame, rate_labels: list, prefix: str, out_dir: str) -> str:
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
    return path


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


# ── CSV C + Plot C  (latency CDF comparison) ──────────────────────────────

def _csv_c(df: pd.DataFrame, prefix: str, out_dir: str) -> str:
    """Average latency percentiles across all rate_labels per scheduler."""
    rows = []
    for pct, col in zip(PERCENTILES, PCT_COLS):
        row = {"percentile_pct": pct}
        for sched in SCHEDULERS:
            sub = df[df["scheduler"] == sched]
            row[f"{sched}_latency_ms"] = sub[col].mean() if not sub.empty else float("nan")
        rows.append(row)

    cdf_df = pd.DataFrame(rows)
    path = os.path.join(out_dir, f"{prefix}_latency_vs_cdf.csv")
    cdf_df.to_csv(path, index=False)
    print(f"  [csv]   {path}")
    return path


def _plot_c(df: pd.DataFrame, prefix: str, out_dir: str) -> None:
    """
    CDF-style chart: x = latency (ms), y = percentile (25/50/75/95/99).
    Each scheduler is one curve; points are the 5 percentile levels.
    """
    fig, ax = plt.subplots(figsize=(8, 5))
    for sched, color, marker in zip(SCHEDULERS, COLORS, MARKERS):
        sub = df[df["scheduler"] == sched]
        if sub.empty:
            continue
        avg_lats = [sub[col].mean() for col in PCT_COLS]
        ax.plot(avg_lats, PERCENTILES, label=sched, color=color, marker=marker,
                linewidth=1.8, markersize=6)

    # light reference lines at each percentile level
    for pct in PERCENTILES:
        ax.axhline(pct, color="grey", linewidth=0.5, linestyle=":")

    ax.set_xlabel("Executed request latency (ms)")
    ax.set_ylabel("Percentile (%)")
    ax.set_yticks(PERCENTILES)
    ax.set_yticklabels([f"p{p}" for p in PERCENTILES])
    ax.set_title(
        f"Executed Latency CDF incl. SLO misses ({prefix.split('_')[2].upper()})")
    ax.legend()
    ax.grid(True, linestyle="--", alpha=0.5)
    _savefig(fig, os.path.join(out_dir, f"{prefix}_latency_vs_cdf.png"))


# ── main per-file processing ───────────────────────────────────────────────

def process(csv_path: str, out_dir: str, today: str) -> None:
    trace_type = _detect_type(csv_path)
    print(f"\n=== Processing {trace_type.upper()} : {csv_path} ===")

    df = pd.read_csv(csv_path)

    # Ensure numeric columns are actually numeric (guards against stray strings)
    for col in ["csv_total_tasks", "success_count", "avg_utilization_pct"] + PCT_COLS:
        if col in df.columns:
            df[col] = pd.to_numeric(df[col], errors="coerce")

    # Sort rows by task volume; keep stable order within each rate_label
    df = df.sort_values(["csv_total_tasks", "scheduler"]).reset_index(drop=True)
    rate_labels = _rate_order(df)

    prefix = f"comparison_{today}_{trace_type}"

    # ---- CSV A + Plot A ----
    _csv_a(df, rate_labels, prefix, out_dir)
    _plot_a(df, rate_labels, prefix, out_dir)

    # ---- CSV B + Plot B ----
    _csv_b(df, rate_labels, prefix, out_dir)
    _plot_b(df, rate_labels, prefix, out_dir)

    # ---- CSV C + Plot C ----
    _csv_c(df, prefix, out_dir)
    _plot_c(df, prefix, out_dir)


# ── entry point ────────────────────────────────────────────────────────────

def main() -> None:
    if len(sys.argv) < 2:
        print(
            "Usage: python scripts/plot_trace_comparison.py "
            "<trace_mmpp.csv> [<trace_poisson.csv>]",
            file=sys.stderr,
        )
        sys.exit(1)

    input_paths = sys.argv[1:]

    # Output directory: plot/ sibling of the first input file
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
