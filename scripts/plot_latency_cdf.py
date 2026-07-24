#!/usr/bin/env python3
"""
scripts/plot_latency_cdf.py

Read one or two trace summary CSVs (trace_mmpp_*.csv / trace_poisson_*.csv)
and a specific task_num (rate_label, e.g. "2k", "4k"), then generate a
latency CDF comparison CSV and plot for that load level.

Usage:
    python scripts/plot_latency_cdf.py <trace_mmpp.csv> <trace_poisson.csv> <task_num>
    python scripts/plot_latency_cdf.py <trace.csv> <task_num>   # single file

    task_num examples: 2k  4k  8k  16k  32k

Output (written to <dir_of_first_input>/plot/):
  Per input file one CSV and one PNG:
    comparison_<YYYYMMDD>_<mmpp|poisson>_<task_num>_latency_vs_cdf.{csv,png}
"""

import sys
import os
from datetime import date

import pandas as pd
import matplotlib
matplotlib.use("Agg")  # non-interactive backend (no display required)
import matplotlib.pyplot as plt

# ── constants ──────────────────────────────────────────────────────────────
SCHEDULERS  = ["Clockwork", "Proteus", "Shepherd", "CocoServe"]
COLORS      = ["#1f77b4", "#ff7f0e", "#2ca02c", "#d62728"]
MARKERS     = ["o", "s", "^", "D"]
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


def _savefig(fig, path: str) -> None:
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)
    print(f"  [plot]  {path}")


# ── CSV + Plot (latency CDF for a specific task_num) ──────────────────────

def _csv_cdf(df: pd.DataFrame, prefix: str, task_num: str, out_dir: str) -> None:
    """Write one row per percentile, one column per scheduler."""
    rows = []
    for pct, col in zip(PERCENTILES, PCT_COLS):
        row = {"percentile_pct": pct}
        for sched in SCHEDULERS:
            sub = df[df["scheduler"] == sched]
            if sub.empty or col not in sub.columns:
                row[f"{sched}_latency_ms"] = float("nan")
            else:
                # If multiple rows exist for this scheduler+task_num, average them
                row[f"{sched}_latency_ms"] = sub[col].mean()
        rows.append(row)

    cdf_df = pd.DataFrame(rows)
    path = os.path.join(out_dir, f"{prefix}_latency_vs_cdf.csv")
    cdf_df.to_csv(path, index=False)
    print(f"  [csv]   {path}")


def _plot_cdf(df: pd.DataFrame, prefix: str, task_num: str,
              trace_type: str, out_dir: str) -> None:
    """
    CDF-style chart: x = latency (ms), y = percentile (25/50/75/95/99).
    One curve per scheduler, using only data for the selected task_num.
    """
    fig, ax = plt.subplots(figsize=(8, 5))

    for sched, color, marker in zip(SCHEDULERS, COLORS, MARKERS):
        sub = df[df["scheduler"] == sched]
        if sub.empty:
            continue
        lats = [sub[col].mean() for col in PCT_COLS]
        ax.plot(lats, PERCENTILES, label=sched, color=color, marker=marker,
                linewidth=1.8, markersize=6)

    # horizontal reference lines at each percentile level
    for pct in PERCENTILES:
        ax.axhline(pct, color="grey", linewidth=0.5, linestyle=":")

    ax.set_xlabel("Executed request latency (ms)")
    ax.set_ylabel("Percentile")
    ax.set_yticks(PERCENTILES)
    ax.set_yticklabels([f"p{p}" for p in PERCENTILES])
    ax.set_title(
        f"Executed Latency CDF incl. SLO misses - {trace_type.upper()} task_num={task_num}")
    ax.legend()
    ax.grid(True, linestyle="--", alpha=0.5)

    path = os.path.join(out_dir, f"{prefix}_latency_vs_cdf.png")
    _savefig(fig, path)


# ── main per-file processing ───────────────────────────────────────────────

def process(csv_path: str, task_num: str, out_dir: str, today: str) -> None:
    trace_type = _detect_type(csv_path)
    print(f"\n=== Processing {trace_type.upper()} : {csv_path}  [task_num={task_num}] ===")

    df = pd.read_csv(csv_path)

    # Coerce numeric columns
    for col in PCT_COLS:
        if col in df.columns:
            df[col] = pd.to_numeric(df[col], errors="coerce")

    # Filter to the requested task_num (rate_label)
    available = df["rate_label"].unique().tolist() if "rate_label" in df.columns else []
    filtered = df[df["rate_label"] == task_num]

    if filtered.empty:
        print(
            f"  [WARNING] No data found for task_num='{task_num}'. "
            f"Available labels: {sorted(available)}",
            file=sys.stderr,
        )
        return

    prefix = f"comparison_{today}_{trace_type}_{task_num}"

    _csv_cdf(filtered, prefix, task_num, out_dir)
    _plot_cdf(filtered, prefix, task_num, trace_type, out_dir)


# ── entry point ────────────────────────────────────────────────────────────

def main() -> None:
    # Accept either:
    #   <csv1> <csv2> <task_num>
    #   <csv1> <task_num>
    args = sys.argv[1:]

    if len(args) < 2:
        print(
            "Usage: python scripts/plot_latency_cdf.py "
            "<trace_mmpp.csv> [<trace_poisson.csv>] <task_num>",
            file=sys.stderr,
        )
        sys.exit(1)

    task_num   = args[-1]          # last argument is always task_num
    csv_paths  = args[:-1]         # everything before it is CSV paths

    first_abs = os.path.abspath(csv_paths[0])
    out_dir   = os.path.join(os.path.dirname(first_abs), "plot")
    os.makedirs(out_dir, exist_ok=True)
    print(f"Output directory: {out_dir}")

    today = date.today().strftime("%Y%m%d")

    for csv_path in csv_paths:
        if not os.path.isfile(csv_path):
            print(f"[WARNING] File not found, skipping: {csv_path}", file=sys.stderr)
            continue
        process(csv_path, task_num, out_dir, today)

    print("\nDone.")


if __name__ == "__main__":
    main()
