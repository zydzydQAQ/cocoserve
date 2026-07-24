#!/usr/bin/env python3
"""
Plot CocoServe parameter sensitivity results.

Usage:
    python3 scripts/plot_cocoserve_sensitivity.py
    python3 scripts/plot_cocoserve_sensitivity.py outputs/250/sensitivity/cocoserve_sensitivity_YYYYMMDD_HHMMSS_summary.csv

Outputs are written to <summary_dir>/plot/.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd


DEFAULT_GLOB = Path("outputs/250/sensitivity").glob("*_summary.csv")

SWEEPS = {
    "planner_period_ms": {
        "label": "Planner Period (ms)",
        "values": [50, 100, 200, 500, 1000, 2000],
        "filename": "cocoserve_sensitivity_planner_period_ms_goodput.png",
    },
    "smoothing_window_ms": {
        "label": "Smoothing Window (ms)",
        "values": [50, 100, 200, 500, 1000],
        "filename": "cocoserve_sensitivity_smoothing_window_ms_goodput.png",
    },
    "urgency_alpha": {
        "label": "Urgency Alpha",
        "values": [0, 1, 3, 6, 9],
        "filename": "cocoserve_sensitivity_urgency_alpha_goodput.png",
    },
}

DISTS = ["poisson", "mmpp"]
DIST_LABELS = {"poisson": "Poisson", "mmpp": "MMPP"}
RATES = ["2k", "4k", "8k", "16k"]
COLORS = {
    "2k": "#1f77b4",
    "4k": "#ff7f0e",
    "8k": "#2ca02c",
    "16k": "#d62728",
}
MARKERS = {
    "2k": "o",
    "4k": "s",
    "8k": "^",
    "16k": "D",
}

REQUIRED_COLUMNS = {
    "sweep",
    "param_value",
    "dist_type",
    "rate_label",
    "runs_ok",
    "goodput_pct_mean",
    "goodput_pct_std",
}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Plot CocoServe sensitivity goodput from summary CSV."
    )
    parser.add_argument(
        "summary_csv",
        nargs="?",
        help="Sensitivity summary CSV. Defaults to latest outputs/250/sensitivity/*_summary.csv.",
    )
    return parser.parse_args()


def latest_summary_csv() -> Path:
    candidates = sorted(DEFAULT_GLOB, key=lambda p: p.stat().st_mtime, reverse=True)
    if not candidates:
        raise FileNotFoundError("No summary CSV found under outputs/250/sensitivity")
    return candidates[0]


def load_summary(path: Path) -> pd.DataFrame:
    df = pd.read_csv(path)
    missing = sorted(REQUIRED_COLUMNS - set(df.columns))
    if missing:
        raise ValueError(f"Missing required columns in {path}: {missing}")

    for col in ["param_value", "runs_ok", "goodput_pct_mean", "goodput_pct_std"]:
        df[col] = pd.to_numeric(df[col], errors="coerce")

    df = df[df["sweep"].isin(SWEEPS.keys())].copy()
    df = df[df["dist_type"].isin(DISTS)].copy()
    df = df[df["rate_label"].isin(RATES)].copy()

    if df.empty:
        raise ValueError("No plottable sensitivity rows found")

    bad_runs = df[df["runs_ok"] != 5]
    if not bad_runs.empty:
        sample = bad_runs[["sweep", "param_value", "dist_type", "rate_label", "runs_ok"]]
        raise ValueError(
            "Expected runs_ok=5 for every plotted group. Offending rows:\n"
            + sample.to_string(index=False)
        )

    expected = []
    for sweep, spec in SWEEPS.items():
        for value in spec["values"]:
            for dist in DISTS:
                for rate in RATES:
                    expected.append((sweep, value, dist, rate))
    present = set(
        zip(
            df["sweep"],
            df["param_value"].astype(int),
            df["dist_type"],
            df["rate_label"],
        )
    )
    missing_groups = [item for item in expected if item not in present]
    if missing_groups:
        raise ValueError(f"Missing plotted groups: {missing_groups[:10]}")

    return df


def export_plot_data(df: pd.DataFrame, out_dir: Path) -> Path:
    rows = []
    for sweep, spec in SWEEPS.items():
        for dist in DISTS:
            for rate in RATES:
                sub = df[
                    (df["sweep"] == sweep)
                    & (df["dist_type"] == dist)
                    & (df["rate_label"] == rate)
                ].copy()
                sub["param_value"] = sub["param_value"].astype(int)
                sub = sub.set_index("param_value").reindex(spec["values"]).reset_index()
                for idx, row in sub.iterrows():
                    rows.append(
                        {
                            "sweep": sweep,
                            "param_value": spec["values"][idx],
                            "dist_type": dist,
                            "rate_label": rate,
                            "goodput_pct_mean": row["goodput_pct_mean"],
                            "goodput_pct_std": row["goodput_pct_std"],
                        }
                    )

    plot_df = pd.DataFrame(rows)
    path = out_dir / "cocoserve_sensitivity_goodput_plot_data.csv"
    plot_df.to_csv(path, index=False)
    print(f"[csv]  {path}")
    return path


def style_axes(ax, sweep: str, dist: str, include_xlabel: bool = True) -> None:
    spec = SWEEPS[sweep]
    xs = list(range(len(spec["values"])))
    ax.set_xticks(xs)
    ax.set_xticklabels([str(v) for v in spec["values"]])
    if include_xlabel:
        ax.set_xlabel(spec["label"])
    ax.set_ylabel("Goodput (%)")
    ax.set_ylim(0, 105)
    ax.set_title(DIST_LABELS[dist])
    ax.grid(True, linestyle="--", linewidth=0.6, alpha=0.45)


def plot_sweep(df: pd.DataFrame, sweep: str, out_dir: Path) -> Path:
    spec = SWEEPS[sweep]
    fig, axes = plt.subplots(1, 2, figsize=(11, 4.2), sharey=True)
    xs = list(range(len(spec["values"])))

    for ax, dist in zip(axes, DISTS):
        for rate in RATES:
            sub = df[
                (df["sweep"] == sweep)
                & (df["dist_type"] == dist)
                & (df["rate_label"] == rate)
            ].copy()
            sub["param_value"] = sub["param_value"].astype(int)
            sub = sub.set_index("param_value").reindex(spec["values"])
            ax.errorbar(
                xs,
                sub["goodput_pct_mean"],
                yerr=sub["goodput_pct_std"],
                label=rate,
                color=COLORS[rate],
                marker=MARKERS[rate],
                linewidth=1.8,
                markersize=5,
                capsize=3,
            )
        style_axes(ax, sweep, dist)

    axes[0].legend(title="Load", loc="lower left")
    fig.suptitle(f"CocoServe Goodput Sensitivity: {spec['label']}", y=1.03)
    fig.tight_layout()

    path = out_dir / spec["filename"]
    fig.savefig(path, dpi=180, bbox_inches="tight")
    plt.close(fig)
    print(f"[plot] {path}")
    return path


def plot_grid(df: pd.DataFrame, out_dir: Path) -> Path:
    fig, axes = plt.subplots(3, 2, figsize=(11, 10.5), sharey=True)

    for row_idx, sweep in enumerate(SWEEPS.keys()):
        spec = SWEEPS[sweep]
        xs = list(range(len(spec["values"])))
        for col_idx, dist in enumerate(DISTS):
            ax = axes[row_idx][col_idx]
            for rate in RATES:
                sub = df[
                    (df["sweep"] == sweep)
                    & (df["dist_type"] == dist)
                    & (df["rate_label"] == rate)
                ].copy()
                sub["param_value"] = sub["param_value"].astype(int)
                sub = sub.set_index("param_value").reindex(spec["values"])
                ax.errorbar(
                    xs,
                    sub["goodput_pct_mean"],
                    yerr=sub["goodput_pct_std"],
                    label=rate,
                    color=COLORS[rate],
                    marker=MARKERS[rate],
                    linewidth=1.6,
                    markersize=4.5,
                    capsize=2.5,
                )
            style_axes(ax, sweep, dist, include_xlabel=True)
            if col_idx == 0:
                ax.set_ylabel(f"{spec['label']}\nGoodput (%)")
            else:
                ax.set_ylabel("")

    handles, labels = axes[0][0].get_legend_handles_labels()
    fig.legend(handles, labels, title="Load", loc="upper center", ncol=4)
    fig.suptitle("CocoServe Goodput Sensitivity", y=0.995)
    fig.tight_layout(rect=(0, 0, 1, 0.955))

    path = out_dir / "cocoserve_sensitivity_goodput_grid.png"
    fig.savefig(path, dpi=180, bbox_inches="tight")
    plt.close(fig)
    print(f"[plot] {path}")
    return path


def main() -> int:
    args = parse_args()
    summary_path = Path(args.summary_csv) if args.summary_csv else latest_summary_csv()
    if not summary_path.exists():
        raise FileNotFoundError(summary_path)

    out_dir = summary_path.parent / "plot"
    out_dir.mkdir(parents=True, exist_ok=True)

    print(f"[input] {summary_path}")
    print(f"[out]   {out_dir}")

    df = load_summary(summary_path)
    export_plot_data(df, out_dir)
    for sweep in SWEEPS.keys():
        plot_sweep(df, sweep, out_dir)
    plot_grid(df, out_dir)

    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"[error] {exc}", file=sys.stderr)
        raise SystemExit(1)
