#!/usr/bin/env python3
"""Plot scalability experiments using SLO goodput."""

from __future__ import annotations

import argparse
from pathlib import Path
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker as mticker
import pandas as pd


DEFAULT_DIR = Path("outputs/250/scalability")
SCHEDULERS = ["Clockwork", "Proteus", "Shepherd", "CocoServe"]
COLORS = {
    "Clockwork": "#ff7f0e",
    "Proteus": "#9467bd",
    "Shepherd": "#2ca02c",
    "CocoServe": "#1f77b4",
}
MARKERS = {
    "Clockwork": "o",
    "Proteus": "s",
    "Shepherd": "^",
    "CocoServe": "D",
}
DIST_LABELS = {"poisson": "Poisson", "mmpp": "MMPP"}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Plot SLO-goodput scalability results.")
    parser.add_argument(
        "summary_csv",
        nargs="?",
        help="scalability_slo_goodput_summary_*.csv; defaults to newest under outputs/250/scalability",
    )
    parser.add_argument("--out-dir", default=None, help="output directory")
    return parser.parse_args()


def latest_summary() -> Path | None:
    files = sorted(
        DEFAULT_DIR.glob("scalability_slo_goodput_summary_*.csv"),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    return files[0] if files else None


def rate_to_int(label: str) -> int:
    label = str(label)
    if label.endswith("k"):
        return int(label[:-1]) * 1000
    return int(label)


def kfmt(value: float, _pos=None) -> str:
    if abs(value) >= 1000:
        scaled = value / 1000
        if abs(scaled) < 10 and abs(scaled - round(scaled)) > 1e-6:
            return f"{scaled:.1f}k"
        return f"{scaled:.0f}k"
    return f"{value:.0f}"


def load_data(path: Path) -> pd.DataFrame:
    df = pd.read_csv(path)
    required = {
        "experiment_type",
        "dist_type",
        "rate_label",
        "worker_count",
        "scheduler",
        "trace_seconds",
        "success_count",
        "slo_goodput",
    }
    missing = required - set(df.columns)
    if missing:
        raise SystemExit(f"[ERROR] missing columns: {sorted(missing)}")

    numeric = [
        "worker_count",
        "trace_seconds",
        "csv_total_tasks",
        "total_tasks",
        "success_count",
        "slo_goodput",
        "goodput_pct",
        "executed_count",
        "executed_slo_miss_count",
        "rejected_count",
        "missing_count",
        "avg_utilization_pct",
        "latency_p99_ms",
        "runs",
        "runs_ok",
    ]
    for col in numeric:
        if col in df.columns:
            df[col] = pd.to_numeric(df[col], errors="coerce")

    df["rate_order"] = df["rate_label"].map(rate_to_int)
    df["scheduler"] = pd.Categorical(df["scheduler"], categories=SCHEDULERS, ordered=True)
    return df.sort_values(["experiment_type", "dist_type", "worker_count", "rate_order", "scheduler"])


def export_plot_data(df: pd.DataFrame, out_dir: Path) -> None:
    out_path = out_dir / "cocoserve_scalability_slo_goodput_plot_data.csv"
    cols = [
        "experiment_type",
        "dist_type",
        "rate_label",
        "worker_count",
        "scheduler",
        "runs",
        "runs_ok",
        "trace_seconds",
        "csv_total_tasks",
        "success_count",
        "slo_goodput",
        "goodput_pct",
        "avg_utilization_pct",
        "latency_p99_ms",
    ]
    cols = [col for col in cols if col in df.columns]
    df[cols].to_csv(out_path, index=False)
    print(f"[csv]  {out_path}")


def plot_load(df: pd.DataFrame, out_dir: Path) -> None:
    sub = df[df["experiment_type"] == "load"].copy()
    if sub.empty:
        print("[warn] no load scalability rows", file=sys.stderr)
        return

    dists = [d for d in ["poisson", "mmpp"] if d in set(sub["dist_type"])]
    workers = sorted(sub["worker_count"].dropna().astype(int).unique())
    fig, axes = plt.subplots(
        len(dists),
        len(workers),
        figsize=(4.1 * len(workers), 3.4 * len(dists)),
        sharey=True,
        squeeze=False,
    )

    for row_idx, dist in enumerate(dists):
        for col_idx, worker in enumerate(workers):
            ax = axes[row_idx][col_idx]
            cell = sub[(sub["dist_type"] == dist) & (sub["worker_count"] == worker)]
            for scheduler in SCHEDULERS:
                s = cell[cell["scheduler"] == scheduler].sort_values("rate_order")
                if s.empty:
                    continue
                ax.plot(
                    s["rate_label"],
                    s["slo_goodput"],
                    marker=MARKERS[scheduler],
                    color=COLORS[scheduler],
                    linewidth=1.8,
                    markersize=5,
                    label=scheduler,
                )
            ax.set_title(f"{DIST_LABELS.get(dist, dist)} / W={worker}")
            ax.set_xlabel("Arrival Rate")
            ax.grid(True, linestyle="--", alpha=0.4)
            ax.yaxis.set_major_formatter(mticker.FuncFormatter(kfmt))
            if col_idx == 0:
                ax.set_ylabel("SLO Goodput (req/s)")
            if row_idx == 0 and col_idx == len(workers) - 1:
                ax.legend(fontsize=8, loc="best")

    fig.suptitle("Load Scalability: SLO Goodput vs Arrival Rate", y=1.02)
    fig.text(0.5, -0.01, "SLO goodput = success_count / trace_seconds", ha="center", fontsize=10)
    fig.tight_layout()
    out_path = out_dir / "cocoserve_scalability_load_slo_goodput.png"
    fig.savefig(out_path, dpi=180, bbox_inches="tight")
    plt.close(fig)
    print(f"[plot] {out_path}")


def plot_resource(df: pd.DataFrame, out_dir: Path) -> None:
    sub = df[df["experiment_type"] == "resource"].copy()
    if sub.empty:
        print("[warn] no resource scalability rows", file=sys.stderr)
        return

    dists = [d for d in ["poisson", "mmpp"] if d in set(sub["dist_type"])]
    fig, axes = plt.subplots(1, len(dists), figsize=(5.2 * len(dists), 4.0), sharey=True)
    if len(dists) == 1:
        axes = [axes]

    for ax, dist in zip(axes, dists):
        cell = sub[sub["dist_type"] == dist]
        for scheduler in SCHEDULERS:
            s = cell[cell["scheduler"] == scheduler].sort_values("worker_count")
            if s.empty:
                continue
            ax.plot(
                s["worker_count"],
                s["slo_goodput"],
                marker=MARKERS[scheduler],
                color=COLORS[scheduler],
                linewidth=1.9,
                markersize=5,
                label=scheduler,
            )
        ax.set_title(DIST_LABELS.get(dist, dist))
        ax.set_xlabel("Workers")
        ax.grid(True, linestyle="--", alpha=0.4)
        ax.yaxis.set_major_formatter(mticker.FuncFormatter(kfmt))
        ax.legend(fontsize=8, loc="best")
    axes[0].set_ylabel("SLO Goodput (req/s)")

    fig.suptitle("Resource Scalability: SLO Goodput vs Workers", y=1.02)
    fig.text(0.5, -0.02, "SLO goodput = success_count / trace_seconds; load fixed at 128k", ha="center", fontsize=10)
    fig.tight_layout()
    out_path = out_dir / "cocoserve_scalability_resource_slo_goodput.png"
    fig.savefig(out_path, dpi=180, bbox_inches="tight")
    plt.close(fig)
    print(f"[plot] {out_path}")


def print_checks(df: pd.DataFrame) -> None:
    bad_runs = df[(df.get("runs_ok", 1) < df.get("runs", 1))] if "runs_ok" in df.columns and "runs" in df.columns else pd.DataFrame()
    if not bad_runs.empty:
        print("[warn] some groups have failed runs:")
        print(bad_runs[["experiment_type", "dist_type", "rate_label", "worker_count", "scheduler", "runs", "runs_ok"]].to_string(index=False))

    derived = df["success_count"] / df["trace_seconds"].replace(0, pd.NA)
    max_delta = (derived - df["slo_goodput"]).abs().max()
    print(f"[check] max |success_count/trace_seconds - slo_goodput| = {max_delta:.6f}")
    print(f"[check] rows={len(df)} load_rows={(df['experiment_type'] == 'load').sum()} resource_rows={(df['experiment_type'] == 'resource').sum()}")


def main() -> int:
    args = parse_args()
    summary = Path(args.summary_csv) if args.summary_csv else latest_summary()
    if not summary or not summary.exists():
        raise SystemExit("[ERROR] no scalability summary CSV found")

    out_dir = Path(args.out_dir) if args.out_dir else summary.parent / "plot"
    out_dir.mkdir(parents=True, exist_ok=True)

    print(f"[input] {summary}")
    print(f"[out]   {out_dir}")
    df = load_data(summary)
    print_checks(df)
    export_plot_data(df, out_dir)
    plot_load(df, out_dir)
    plot_resource(df, out_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
