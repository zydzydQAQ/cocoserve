#!/usr/bin/env python3
"""Render a compact overview of the bundled CocoServe reference results."""

from __future__ import annotations

import csv
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt


ROOT = Path(__file__).resolve().parents[1]
REFERENCE = ROOT / "results" / "reference"
OUTPUT = REFERENCE / "figures"

COLORS = {
    "Clockwork": "#4C78A8",
    "Proteus": "#F58518",
    "Shepherd": "#54A24B",
    "CocoServe": "#E45756",
    "CocoServe-NoUrgency": "#B279A2",
    "CocoServe-NoNWC": "#FF9DA6",
}


def read_csv(name: str) -> list[dict[str, str]]:
    with (REFERENCE / name).open(newline="", encoding="utf-8") as stream:
        return list(csv.DictReader(stream))


def plot_performance(axis: plt.Axes) -> None:
    rows = read_csv("performance_success_count.csv")
    x = [int(row["task_num"]) for row in rows]
    for scheduler in ["Clockwork", "Proteus", "Shepherd", "CocoServe"]:
        y = [int(row[f"{scheduler}_success_count"]) for row in rows]
        axis.plot(x, y, marker="o", label=scheduler, color=COLORS[scheduler])
    axis.set_title("SLO goodput under increasing load")
    axis.set_xlabel("Offered requests")
    axis.set_ylabel("On-time completions")
    axis.grid(alpha=0.25)


def plot_latency(axis: plt.Axes) -> None:
    rows = read_csv("latency_cdf.csv")
    x = [float(row["percentile_pct"]) for row in rows]
    for scheduler in ["Clockwork", "Proteus", "Shepherd", "CocoServe"]:
        y = [float(row[f"{scheduler}_latency_ms"]) for row in rows]
        axis.plot(x, y, marker="o", label=scheduler, color=COLORS[scheduler])
    axis.set_title("Successful-request latency")
    axis.set_xlabel("Percentile")
    axis.set_ylabel("Latency (ms)")
    axis.grid(alpha=0.25)


def plot_scalability(axis: plt.Axes) -> None:
    rows = read_csv("scalability.csv")
    x = [int(row["worker_count"]) for row in rows]
    for scheduler in ["Clockwork", "Proteus", "Shepherd", "CocoServe"]:
        y = [
            float(row[f"Poisson_{scheduler}_goodput_rps"])
            for row in rows
        ]
        axis.plot(x, y, marker="o", label=scheduler, color=COLORS[scheduler])
    axis.set_title("Poisson-load scalability")
    axis.set_xlabel("Workers")
    axis.set_ylabel("SLO goodput (req/s)")
    axis.grid(alpha=0.25)


def plot_dataplane(axis: plt.Axes) -> None:
    rows = read_csv("dataplane_ablation.csv")
    schedulers = [
        "Clockwork",
        "CocoServe-NoUrgency",
        "CocoServe-NoNWC",
        "CocoServe",
    ]
    for scheduler in schedulers:
        selected = sorted(
            (row for row in rows if row["scheduler"] == scheduler),
            key=lambda row: int(row["slo_ms"]),
        )
        axis.plot(
            [int(row["slo_ms"]) for row in selected],
            [float(row["goodput_pct"]) for row in selected],
            marker="o",
            label=scheduler,
            color=COLORS[scheduler],
        )
    axis.set_title("Data-plane ablation")
    axis.set_xlabel("SLO (ms)")
    axis.set_ylabel("Goodput (%)")
    axis.grid(alpha=0.25)


def main() -> None:
    OUTPUT.mkdir(parents=True, exist_ok=True)
    figure, axes = plt.subplots(2, 2, figsize=(12, 8), constrained_layout=True)
    plot_performance(axes[0, 0])
    plot_latency(axes[0, 1])
    plot_scalability(axes[1, 0])
    plot_dataplane(axes[1, 1])

    legend_items: dict[str, object] = {}
    for axis in axes.flat:
        handles, labels = axis.get_legend_handles_labels()
        legend_items.update(zip(labels, handles))
    figure.legend(
        list(legend_items.values()),
        list(legend_items),
        loc="lower center",
        bbox_to_anchor=(0.5, -0.02),
        ncol=6,
        frameon=False,
    )
    png = OUTPUT / "reference_overview.png"
    pdf = OUTPUT / "reference_overview.pdf"
    figure.savefig(png, dpi=180, bbox_inches="tight")
    figure.savefig(pdf, bbox_inches="tight")
    print(f"Wrote {png}")
    print(f"Wrote {pdf}")


if __name__ == "__main__":
    main()
