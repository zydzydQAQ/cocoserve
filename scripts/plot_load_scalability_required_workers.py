#!/usr/bin/env python3
"""Plot load scalability as required workers per arrival rate.

The plot answers: for each offered arrival rate, how many workers are required
for a scheduler to satisfy the workload under the SLO target?
"""

from __future__ import annotations

import argparse
from pathlib import Path
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd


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
    parser = argparse.ArgumentParser(
        description="Plot load scalability as minimum required workers."
    )
    parser.add_argument("csv", help="scalability SLO-goodput CSV")
    parser.add_argument(
        "--threshold-pct",
        type=float,
        default=95.0,
        help="SLO-goodput percentage required to call a rate saturated",
    )
    parser.add_argument(
        "--out-dir",
        default=None,
        help="output directory; defaults to <csv_dir>/required_workers",
    )
    return parser.parse_args()


def rate_to_int(label: str) -> int:
    label = str(label)
    if label.endswith("k"):
        return int(label[:-1]) * 1000
    return int(label)


def load_data(path: Path) -> pd.DataFrame:
    df = pd.read_csv(path)
    required = {
        "experiment_type",
        "dist_type",
        "rate_label",
        "worker_count",
        "scheduler",
        "trace_seconds",
        "csv_total_tasks",
        "success_count",
    }
    missing = required - set(df.columns)
    if missing:
        raise SystemExit(f"[ERROR] missing columns: {sorted(missing)}")

    df = df[df["experiment_type"] == "load"].copy()
    for col in [
        "worker_count",
        "trace_seconds",
        "csv_total_tasks",
        "success_count",
        "slo_goodput",
        "goodput_pct",
    ]:
        if col in df.columns:
            df[col] = pd.to_numeric(df[col], errors="coerce")

    df["arrival_rate_rps"] = df["csv_total_tasks"] / df["trace_seconds"]
    df["achieved_pct"] = 100.0 * df["success_count"] / df["csv_total_tasks"]
    df["rate_order"] = df["rate_label"].map(rate_to_int)
    return df


def required_workers(df: pd.DataFrame, threshold_pct: float) -> pd.DataFrame:
    out = []
    keys = ["dist_type", "rate_label", "rate_order", "scheduler"]
    for key, group in df.groupby(keys, dropna=False):
        dist, rate, rate_order, scheduler = key
        group = group.sort_values("worker_count")
        max_w = int(group["worker_count"].max())
        sat = group[group["achieved_pct"] >= threshold_pct]
        if sat.empty:
            required_w = pd.NA
            plot_w = max_w
            saturated = False
        else:
            required_w = int(sat.iloc[0]["worker_count"])
            plot_w = required_w
            saturated = True
        out.append(
            {
                "dist_type": dist,
                "rate_label": rate,
                "rate_order": rate_order,
                "scheduler": scheduler,
                "required_workers": required_w,
                "plot_workers": plot_w,
                "saturated": saturated,
                "max_observed_workers": max_w,
                "best_goodput_pct": group["achieved_pct"].max(),
                "threshold_pct": threshold_pct,
            }
        )
    result = pd.DataFrame(out)
    result["scheduler"] = pd.Categorical(
        result["scheduler"], categories=SCHEDULERS, ordered=True
    )
    return result.sort_values(["dist_type", "scheduler", "rate_order"])


def plot_required(req: pd.DataFrame, out_dir: Path, threshold_pct: float) -> None:
    dists = [d for d in ["poisson", "mmpp"] if d in set(req["dist_type"])]
    fig_width = max(4.8, 5.4 * len(dists))
    fig, axes = plt.subplots(1, len(dists), figsize=(fig_width, 4.2), sharey=True)
    if len(dists) == 1:
        axes = [axes]

    max_observed = int(req["max_observed_workers"].max()) if not req.empty else 0
    y_top = max_observed + max(2, int(max_observed * 0.15))

    for ax, dist in zip(axes, dists):
        sub = req[req["dist_type"] == dist]
        rates = sorted(sub["rate_label"].dropna().unique(), key=rate_to_int)
        x = list(range(len(rates)))
        x_pos = {rate: idx for idx, rate in enumerate(rates)}

        for scheduler in SCHEDULERS:
            s = sub[sub["scheduler"] == scheduler].sort_values("rate_order")
            if s.empty:
                continue
            sat_s = s[s["saturated"]]
            if not sat_s.empty:
                ax.plot(
                    [x_pos[r] for r in sat_s["rate_label"]],
                    sat_s["plot_workers"],
                    color=COLORS[scheduler],
                    linewidth=1.8,
                    label=scheduler,
                    alpha=0.95,
                )
                ax.scatter(
                    [x_pos[r] for r in sat_s["rate_label"]],
                    sat_s["plot_workers"],
                    marker=MARKERS[scheduler],
                    color=COLORS[scheduler],
                    s=45,
                    zorder=3,
                )
            censored = s[~s["saturated"]]
            if not censored.empty:
                ax.scatter(
                    [x_pos[r] for r in censored["rate_label"]],
                    [y_top] * len(censored),
                    marker=MARKERS[scheduler],
                    facecolors="none",
                    edgecolors=COLORS[scheduler],
                    label=scheduler if sat_s.empty else None,
                    s=55,
                    zorder=3,
                )

        ax.set_xticks(x)
        ax.set_xticklabels(rates)
        if rates:
            ax.set_xlim(-0.5, len(rates) - 0.5)
        ax.set_xlabel("Arrival Rate")
        ax.set_title(DIST_LABELS.get(dist, dist))
        ax.grid(True, linestyle="--", alpha=0.4)
        ax.set_ylim(bottom=0, top=y_top + 1)
        ax.legend(fontsize=8, loc="upper left")
        if y_top > max_observed:
            ax.text(
                0.98,
                0.96,
                f">{max_observed}",
                transform=ax.transAxes,
                ha="right",
                va="top",
                fontsize=9,
            )

    axes[0].set_ylabel("Required Workers")
    fig.suptitle(
        f"Load Scalability: Workers Required for >= {threshold_pct:.0f}% SLO Goodput",
        y=1.02,
    )
    fig.text(
        0.5,
        -0.02,
        "Open markers indicate the threshold was not reached within observed worker counts.",
        ha="center",
        fontsize=9,
    )
    fig.tight_layout()
    out_path = out_dir / "cocoserve_load_required_workers.png"
    fig.savefig(out_path, dpi=180, bbox_inches="tight")
    plt.close(fig)
    print(f"[plot] {out_path}")


def main() -> int:
    args = parse_args()
    csv_path = Path(args.csv)
    out_dir = Path(args.out_dir) if args.out_dir else csv_path.parent / "required_workers"
    out_dir.mkdir(parents=True, exist_ok=True)

    df = load_data(csv_path)
    req = required_workers(df, args.threshold_pct)
    out_csv = out_dir / "cocoserve_load_required_workers_data.csv"
    req.to_csv(out_csv, index=False)
    print(f"[csv]  {out_csv}")
    print(f"[check] input_load_rows={len(df)} required_rows={len(req)}")
    print(
        f"[check] saturated_points={int(req['saturated'].sum())} "
        f"censored_points={int((~req['saturated']).sum())}"
    )
    plot_required(req, out_dir, args.threshold_pct)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
