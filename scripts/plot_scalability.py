#!/usr/bin/env python3
"""
scripts/plot_scalability.py

Read a scalability CSV produced by run_scalability_sweep.sh and generate
a Figure-10-style plot: Goodput (req/s) vs # Workers for four schedulers
under MAF-stable (Poisson) and MAF-bursty (MMPP) workloads.

Usage:
    python scripts/plot_scalability.py <scalability_*.csv> [<scalability_*.csv> ...]

The script expects columns:
    worker_count, workload_type, scheduler, goodput_rps,
    success_count, total_tasks, goodput_pct, avg_utilization_pct,
    latency_p50_ms, latency_p95_ms, latency_p99_ms, latency_avg_ms

Output (written to <dir_of_first_input>/plot/):
    scalability_<YYYYMMDD>_goodput_vs_workers.png
    scalability_<YYYYMMDD>_goodput_vs_workers.csv   (pivot table)
    scalability_<YYYYMMDD>_utilization_vs_workers.png  (optional secondary plot)
"""

import sys
import os
import glob
from datetime import date

import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker

# ── constants ──────────────────────────────────────────────────────────────
SCHEDULERS = ["Clockwork", "Proteus", "Shepherd", "CocoServe"]
COLORS     = ["#ff7f0e", "#9467bd", "#2ca02c", "#1f77b4"]   # orange, purple, green, blue
MARKERS    = ["o", "s", "^", "D"]
LINESTYLES = ["-", "-", "-", "-"]

# Canonical workload-type labels produced by run_scalability_sweep.sh
WORKLOAD_STABLE = "Poisson"
WORKLOAD_BURSTY = "MMPP"
WORKLOAD_BURST  = "burst"

# Display names for subplot titles (matches paper wording)
WORKLOAD_DISPLAY = {
    WORKLOAD_STABLE: "MAF-stable",
    WORKLOAD_BURSTY: "MAF-bursty",
    WORKLOAD_BURST:  "Burst (saturation)",
}


# ── helpers ────────────────────────────────────────────────────────────────

def _savefig(fig: plt.Figure, path: str) -> None:
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)
    print(f"  [plot]  {path}")


def _load_csv(paths: list) -> pd.DataFrame:
    frames = []
    for p in paths:
        if not os.path.isfile(p):
            print(f"[WARNING] File not found, skipping: {p}", file=sys.stderr)
            continue
        df = pd.read_csv(p)
        frames.append(df)
    if not frames:
        raise SystemExit("[ERROR] No valid input files found.")
    df = pd.concat(frames, ignore_index=True)
    for col in ["worker_count", "goodput_rps", "avg_utilization_pct",
                "success_count", "total_tasks", "goodput_pct"]:
        if col in df.columns:
            df[col] = pd.to_numeric(df[col], errors="coerce")
    return df


def _detect_workload_types(df: pd.DataFrame) -> list:
    """Return workload types in preferred display order."""
    found = set(df["workload_type"].dropna().unique())
    # Canonical order: stable → bursty → burst
    ordered = []
    for wt in [WORKLOAD_STABLE, WORKLOAD_BURSTY, WORKLOAD_BURST]:
        if wt in found:
            ordered.append(wt)
    # Any unexpected labels at the end
    for wt in sorted(found):
        if wt not in ordered:
            ordered.append(wt)
    return ordered


def _format_y(value: float, _pos) -> str:
    """Format Y-axis ticks as 'Xk' for values >= 1000."""
    if value >= 1000:
        return f"{value/1000:.0f}k"
    return str(int(value))


# ── main goodput plot ──────────────────────────────────────────────────────

def plot_goodput(df: pd.DataFrame, workload_types: list, out_dir: str, today: str) -> None:
    """Two (or more) subplots: one per workload type, goodput vs workers."""
    n_plots = len(workload_types)
    fig, axes = plt.subplots(
        1, n_plots,
        figsize=(5 * n_plots + 1, 4.5),
        sharey=False,
    )
    if n_plots == 1:
        axes = [axes]

    for ax, wt in zip(axes, workload_types):
        sub = df[df["workload_type"] == wt]
        if sub.empty:
            ax.set_title(WORKLOAD_DISPLAY.get(wt, wt))
            ax.set_visible(False)
            continue

        for sched, color, marker, ls in zip(SCHEDULERS, COLORS, MARKERS, LINESTYLES):
            s = sub[sub["scheduler"] == sched].sort_values("worker_count")
            if s.empty:
                continue
            ax.plot(
                s["worker_count"],
                s["goodput_rps"],
                label=sched,
                color=color,
                marker=marker,
                linestyle=ls,
                linewidth=2.0,
                markersize=6,
            )

        ax.set_xlabel("# Workers", fontsize=12)
        ax.set_ylabel("Goodput (req/s)", fontsize=12)
        ax.set_title(f"({chr(ord('a') + workload_types.index(wt))}) {WORKLOAD_DISPLAY.get(wt, wt)}",
                     fontsize=12)
        ax.yaxis.set_major_formatter(matplotlib.ticker.FuncFormatter(_format_y))
        ax.legend(fontsize=9, loc="upper left")
        ax.grid(True, linestyle="--", alpha=0.4)
        ax.set_xlim(left=0)
        ax.set_ylim(bottom=0)

    fig.suptitle("Scheduler Scalability with Emulated Workers", fontsize=13, y=1.02)
    fig.tight_layout()

    out_path = os.path.join(out_dir, f"scalability_{today}_goodput_vs_workers.png")
    _savefig(fig, out_path)


# ── pivot CSV ─────────────────────────────────────────────────────────────

def export_pivot_csv(df: pd.DataFrame, workload_types: list, out_dir: str, today: str) -> None:
    """Export one pivot CSV: rows=worker_count, cols=(workload_type, scheduler) goodput_rps."""
    frames = []
    for wt in workload_types:
        sub = df[df["workload_type"] == wt]
        pivot = (
            sub.pivot_table(
                index="worker_count",
                columns="scheduler",
                values="goodput_rps",
                aggfunc="mean",
            )
            .reindex(columns=SCHEDULERS)
        )
        pivot.columns = [f"{wt}_{s}_goodput_rps" for s in pivot.columns]
        frames.append(pivot)

    if not frames:
        return
    combined = pd.concat(frames, axis=1).reset_index()
    out_path = os.path.join(out_dir, f"scalability_{today}_goodput_vs_workers.csv")
    combined.to_csv(out_path, index=False)
    print(f"  [csv]   {out_path}")


# ── secondary utilization plot ─────────────────────────────────────────────

def plot_utilization(df: pd.DataFrame, workload_types: list, out_dir: str, today: str) -> None:
    """Secondary plot: avg worker utilization vs # Workers."""
    if "avg_utilization_pct" not in df.columns:
        return
    n_plots = len(workload_types)
    fig, axes = plt.subplots(1, n_plots, figsize=(5 * n_plots + 1, 4.5), sharey=False)
    if n_plots == 1:
        axes = [axes]

    for ax, wt in zip(axes, workload_types):
        sub = df[df["workload_type"] == wt]
        if sub.empty:
            ax.set_visible(False)
            continue

        for sched, color, marker in zip(SCHEDULERS, COLORS, MARKERS):
            s = sub[sub["scheduler"] == sched].sort_values("worker_count")
            if s.empty:
                continue
            ax.plot(
                s["worker_count"],
                s["avg_utilization_pct"],
                label=sched,
                color=color,
                marker=marker,
                linewidth=2.0,
                markersize=6,
            )

        ax.set_xlabel("# Workers", fontsize=12)
        ax.set_ylabel("Avg Worker Utilization (%)", fontsize=12)
        ax.set_title(f"({chr(ord('a') + workload_types.index(wt))}) {WORKLOAD_DISPLAY.get(wt, wt)}",
                     fontsize=12)
        ax.set_ylim(0, 105)
        ax.set_xlim(left=0)
        ax.legend(fontsize=9, loc="upper right")
        ax.grid(True, linestyle="--", alpha=0.4)

    fig.suptitle("Worker Utilization vs # Workers", fontsize=13, y=1.02)
    fig.tight_layout()

    out_path = os.path.join(out_dir, f"scalability_{today}_utilization_vs_workers.png")
    _savefig(fig, out_path)


# ── entry point ────────────────────────────────────────────────────────────

def main() -> None:
    if len(sys.argv) < 2:
        # Auto-discover latest scalability CSV if no argument given
        candidates = sorted(
            glob.glob("outputs/scalability/scalability_*.csv"),
            reverse=True,
        )
        if candidates:
            input_paths = [candidates[0]]
            print(f"[plot_scalability] Auto-detected: {input_paths[0]}")
        else:
            print(
                "Usage: python scripts/plot_scalability.py <scalability_*.csv> [...]",
                file=sys.stderr,
            )
            sys.exit(1)
    else:
        input_paths = sys.argv[1:]

    first_abs = os.path.abspath(input_paths[0])
    out_dir = os.path.join(os.path.dirname(first_abs), "plot")
    os.makedirs(out_dir, exist_ok=True)
    print(f"Output directory: {out_dir}")

    today = date.today().strftime("%Y%m%d")

    df = _load_csv(input_paths)
    print(f"Loaded {len(df)} rows from {len(input_paths)} file(s).")
    print(f"Schedulers   : {sorted(df['scheduler'].dropna().unique())}")
    print(f"Workload types: {sorted(df['workload_type'].dropna().unique())}")
    print(f"Worker counts : {sorted(df['worker_count'].dropna().unique())}")

    workload_types = _detect_workload_types(df)

    plot_goodput(df, workload_types, out_dir, today)
    export_pivot_csv(df, workload_types, out_dir, today)
    plot_utilization(df, workload_types, out_dir, today)

    print("\nDone.")


if __name__ == "__main__":
    main()
