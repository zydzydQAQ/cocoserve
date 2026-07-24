#!/usr/bin/env python3
"""Plot SLO sweep latency percentiles in CDF-style panels.

The x-axis is latency in milliseconds and the y-axis is percentile.  Each
panel corresponds to one SLO value, and each line is one scheduler.
"""

from __future__ import annotations

import argparse
from collections import defaultdict
from datetime import date
from pathlib import Path
import re

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd


SCHEDULERS = ["Clockwork", "Proteus", "Shepherd", "CocoServe"]
MODES = ["Poisson", "MMPP"]
PERCENTILES = [25, 50, 75, 95, 99]
LATENCY_KEYS = {
    25: "latency_p25_ms",
    50: "latency_p50_ms",
    75: "latency_p75_ms",
    95: "latency_p95_ms",
    99: "latency_p99_ms",
}
STYLE = {
    "Clockwork": {"color": "#1f77b4", "marker": "o", "linestyle": "-"},
    "Proteus": {"color": "#ff7f0e", "marker": "s", "linestyle": "--"},
    "Shepherd": {"color": "#2ca02c", "marker": "^", "linestyle": "-."},
    "CocoServe": {"color": "#d62728", "marker": "D", "linestyle": ":"},
}
MODE_LABEL = {"Poisson": "MAF-stable", "MMPP": "MAF-bursty"}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Plot CDF-style latency percentile curves for an SLO sweep."
    )
    parser.add_argument("summary_csv", help="SLO sweep summary CSV")
    parser.add_argument(
        "--log",
        default=None,
        help="SLO sweep log. If omitted, infer from the summary CSV name.",
    )
    parser.add_argument(
        "--out-dir",
        default=None,
        help="output directory; defaults to <summary_csv_dir>/plot",
    )
    return parser.parse_args()


def infer_log_path(summary_csv: Path) -> Path:
    name = summary_csv.name
    candidates = []
    if name.startswith("slo_sweep_executed_latency_"):
        suffix = name.removeprefix("slo_sweep_executed_latency_").removesuffix(".csv")
        candidates.append(summary_csv.with_name(f"slo_sweep_executed_{suffix}.log"))
    if name.startswith("slo_sweep_executed_latency_run1_"):
        suffix = name.removeprefix("slo_sweep_executed_latency_").removesuffix(".csv")
        candidates.append(summary_csv.with_name(f"slo_sweep_executed_{suffix}.log"))
    candidates.append(summary_csv.with_suffix(".log"))
    for path in candidates:
        if path.exists():
            return path
    raise FileNotFoundError(
        "could not infer log path; pass --log explicitly"
    )


def parse_log_percentiles(log_path: Path) -> dict[tuple[str, int, str], dict[int, float]]:
    scheduler_re = re.compile(
        r"Scheduler:\s+(.+?)\s+\(type=\d+\)\s+SLO=(\d+)ms\s+mode=(\w+)"
    )
    values: dict[tuple[str, int, str], list[dict[int, float]]] = defaultdict(list)
    current: tuple[str, int, str] | None = None
    metrics: dict[int, float] | None = None

    with log_path.open("r", encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.strip()
            m = scheduler_re.search(line)
            if m:
                scheduler, slo_ms, mode = m.groups()
                current = (mode, int(slo_ms), scheduler)
                metrics = None
                continue
            if line == "[METRICS_BEGIN]":
                metrics = {}
                continue
            if line == "[METRICS_END]":
                if current is not None and metrics:
                    values[current].append(metrics)
                metrics = None
                continue
            if metrics is None:
                continue
            for pct, key in LATENCY_KEYS.items():
                prefix = f"{key},"
                if line.startswith(prefix):
                    metrics[pct] = float(line[len(prefix):])
                    break

    averaged: dict[tuple[str, int, str], dict[int, float]] = {}
    for key, runs in values.items():
        out = {}
        for pct in PERCENTILES:
            vals = [r[pct] for r in runs if pct in r]
            if vals:
                out[pct] = sum(vals) / len(vals)
        averaged[key] = out
    return averaged


def build_long_data(summary_csv: Path, log_path: Path) -> pd.DataFrame:
    summary = pd.read_csv(summary_csv)
    summary["send_method"] = summary["send_method"].astype(str).str.strip()
    summary["send_method"] = summary["send_method"].replace({"2": "Poisson", "3": "MMPP"})
    summary["slo_ms"] = pd.to_numeric(summary["slo_ms"], errors="coerce").astype(int)

    log_values = parse_log_percentiles(log_path)
    rows = []
    for _, row in summary.iterrows():
        mode = row["send_method"]
        slo_ms = int(row["slo_ms"])
        scheduler = row["scheduler"]
        from_log = log_values.get((mode, slo_ms, scheduler), {})
        for pct in PERCENTILES:
            key = LATENCY_KEYS[pct]
            if pct in from_log:
                latency = from_log[pct]
            elif key in summary.columns and pd.notna(row.get(key)):
                latency = float(row[key])
            else:
                latency = float("nan")
            rows.append(
                {
                    "send_method": mode,
                    "slo_ms": slo_ms,
                    "scheduler": scheduler,
                    "percentile": pct,
                    "latency_ms": latency,
                    "executed_count": row.get("executed_count", float("nan")),
                    "executed_slo_miss_count": row.get(
                        "executed_slo_miss_count", float("nan")
                    ),
                    "rejected_count": row.get("rejected_count", float("nan")),
                    "missing_count": row.get("missing_count", float("nan")),
                }
            )
    return pd.DataFrame(rows)


def plot_mode(df: pd.DataFrame, mode: str, out_dir: Path, today: str) -> Path:
    sub = df[df["send_method"] == mode].copy()
    slos = sorted(sub["slo_ms"].dropna().unique())
    ncols = 4
    nrows = 2
    fig, axes = plt.subplots(nrows, ncols, figsize=(13.2, 6.2), sharey=True)
    axes_flat = axes.ravel()

    for idx, slo_ms in enumerate(slos):
        ax = axes_flat[idx]
        panel = chr(ord("a") + idx)
        panel_df = sub[sub["slo_ms"] == slo_ms]
        for scheduler in SCHEDULERS:
            sched_df = panel_df[panel_df["scheduler"] == scheduler].sort_values(
                "percentile"
            )
            if sched_df.empty:
                continue
            st = STYLE[scheduler]
            ax.plot(
                sched_df["latency_ms"],
                sched_df["percentile"],
                label=scheduler,
                color=st["color"],
                marker=st["marker"],
                linestyle=st["linestyle"],
                linewidth=1.5,
                markersize=4,
            )
        ax.set_title(f"({panel}) SLO={slo_ms} ms", fontsize=10, fontweight="bold")
        ax.set_xlabel("Latency (ms)", fontsize=9)
        ax.grid(True, linestyle="--", alpha=0.45)
        ax.set_ylim(0, 102)
        ax.set_yticks([0, 25, 50, 75, 95, 99])
        if idx % ncols == 0:
            ax.set_ylabel("Percentile (%)", fontsize=9)

    for ax in axes_flat[len(slos):]:
        ax.axis("off")

    handles, labels = axes_flat[0].get_legend_handles_labels()
    fig.legend(
        handles,
        labels,
        loc="upper center",
        bbox_to_anchor=(0.5, 1.0),
        ncol=len(SCHEDULERS),
        fontsize=9,
        frameon=False,
    )
    fig.suptitle(
        f"{MODE_LABEL.get(mode, mode)} Latency Percentiles by SLO",
        fontsize=14,
        fontweight="bold",
        y=1.05,
    )
    fig.text(
        0.5,
        -0.01,
        "Latency includes executed SLO misses; rejected and missing requests are counted separately.",
        ha="center",
        fontsize=9,
    )
    fig.tight_layout(rect=[0, 0.04, 1, 0.92])
    out_path = out_dir / f"slo_latency_percentile_cdf_{mode.lower()}_{today}.png"
    fig.savefig(out_path, dpi=180, bbox_inches="tight")
    plt.close(fig)
    print(f"[plot] {out_path}")
    return out_path


def main() -> int:
    args = parse_args()
    summary_csv = Path(args.summary_csv)
    log_path = Path(args.log) if args.log else infer_log_path(summary_csv)
    out_dir = Path(args.out_dir) if args.out_dir else summary_csv.parent / "plot"
    out_dir.mkdir(parents=True, exist_ok=True)

    long_df = build_long_data(summary_csv, log_path)
    today = date.today().strftime("%Y%m%d")
    data_path = out_dir / f"slo_latency_percentile_cdf_data_{today}.csv"
    long_df.to_csv(data_path, index=False)
    print(f"[csv]  {data_path}")

    for mode in MODES:
        if mode in set(long_df["send_method"]):
            plot_mode(long_df, mode, out_dir, today)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
