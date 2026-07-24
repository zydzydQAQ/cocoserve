#!/usr/bin/env python3
"""Generate table CSVs and simple plots for CocoServe overhead experiments."""

from __future__ import annotations

import argparse
from pathlib import Path
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd


DEFAULT_DIR = Path("outputs/250/overhead")


def latest(pattern: str) -> Path | None:
    files = sorted(DEFAULT_DIR.glob(pattern), key=lambda p: p.stat().st_mtime, reverse=True)
    return files[0] if files else None


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Plot CocoServe overhead summaries.")
    parser.add_argument("--planning", help="planning_overhead_summary_*.csv")
    parser.add_argument("--online", help="online_overhead_summary_*.csv")
    parser.add_argument("--out-dir", default=None, help="output directory")
    return parser.parse_args()


def save_planning(planning_csv: Path, out_dir: Path) -> None:
    df = pd.read_csv(planning_csv)
    if "planner" not in df.columns:
        df["planner"] = "distance"
    numeric = [
        "M", "W", "solve_p50_ms", "solve_p95_ms", "solve_p99_ms",
        "solve_max_ms", "cpu_occupancy_pct", "duty_cycle_p95_pct",
    ]
    for col in numeric:
        df[col] = pd.to_numeric(df[col], errors="coerce")

    planner_order = {"distance": 0, "herd": 1}
    df["planner_order"] = df["planner"].map(planner_order).fillna(99)
    table = df.sort_values(["planner_order", "M", "W"]).drop(columns=["planner_order"])
    table_path = out_dir / "cocoserve_planning_overhead_table.csv"
    table.to_csv(table_path, index=False)
    print(f"[csv]  {table_path}")

    fig, axes = plt.subplots(1, 2, figsize=(11, 4.2))
    colors = {2: "#1f77b4", 5: "#ff7f0e", 10: "#2ca02c", 20: "#d62728"}
    linestyles = {"distance": "-", "herd": "--"}
    markers = {"distance": "o", "herd": "s"}
    for (planner, W), sub in table.groupby(["planner", "W"]):
        sub = sub.sort_values("M")
        label = f"{planner}, W={W}"
        axes[0].plot(
            sub["M"], sub["solve_p95_ms"],
            marker=markers.get(planner, "o"),
            linestyle=linestyles.get(planner, "-"),
            color=colors.get(int(W), None),
            label=label,
        )
        axes[1].plot(
            sub["M"], sub["duty_cycle_p95_pct"],
            marker=markers.get(planner, "o"),
            linestyle=linestyles.get(planner, "-"),
            color=colors.get(int(W), None),
            label=label,
        )

    axes[0].set_xlabel("Active Models (M)")
    axes[0].set_ylabel("Planner Solve P95 (ms)")
    axes[0].set_title("Planning Stage Latency")
    axes[1].set_xlabel("Active Models (M)")
    axes[1].set_ylabel("P95 Duty Cycle (%)")
    axes[1].set_title("Planning Duty Cycle")
    for ax in axes:
        ax.grid(True, linestyle="--", alpha=0.45)
        ax.legend(fontsize=8)
    fig.tight_layout()

    fig_path = out_dir / "cocoserve_planning_overhead.png"
    fig.savefig(fig_path, dpi=180, bbox_inches="tight")
    plt.close(fig)
    print(f"[plot] {fig_path}")

    save_planning_solve_by_workers(table, out_dir)


def save_planning_solve_by_workers(table: pd.DataFrame, out_dir: Path) -> None:
    plot_cols = [
        "planner", "M", "W", "runs", "solve_p50_ms", "solve_p95_ms",
        "solve_p99_ms", "solve_max_ms", "status_ok_count",
    ]
    plot_data = table[[col for col in plot_cols if col in table.columns]].copy()
    plot_data_path = out_dir / "cocoserve_planning_solve_by_workers_data.csv"
    plot_data.to_csv(plot_data_path, index=False)
    print(f"[csv]  {plot_data_path}")

    planners = list(plot_data["planner"].dropna().unique())
    if not planners:
        return

    fig_width = max(6.2, 5.4 * len(planners))
    fig, axes = plt.subplots(1, len(planners), figsize=(fig_width, 4.4), sharey=True)
    if len(planners) == 1:
        axes = [axes]

    model_values = sorted(plot_data["M"].dropna().astype(int).unique())
    cmap = plt.get_cmap("tab10")
    colors = {model: cmap(i % 10) for i, model in enumerate(model_values)}
    positive_p95 = plot_data.loc[plot_data["solve_p95_ms"] > 0, "solve_p95_ms"]
    use_log_y = (
        len(positive_p95) > 0
        and positive_p95.max() / max(positive_p95.min(), 1e-9) >= 50
    )

    for ax, planner in zip(axes, planners):
        sub_planner = plot_data[plot_data["planner"] == planner].copy()
        workers = sorted(sub_planner["W"].dropna().astype(int).unique())
        for model in model_values:
            sub = sub_planner[sub_planner["M"].astype(int) == model].sort_values("W")
            if sub.empty:
                continue
            ax.plot(
                sub["W"],
                sub["solve_p95_ms"],
                marker="o",
                linewidth=1.8,
                color=colors[model],
                label=f"M={model}",
            )
        ax.set_xlabel("Workers (W)")
        ax.set_xticks(workers)
        ax.set_title(f"{planner} planner" if len(planners) > 1 else "Planner Solve Latency")
        ax.grid(True, which="both", linestyle="--", alpha=0.45)
        ax.legend(title="Active models", fontsize=8, title_fontsize=8)
        if use_log_y:
            ax.set_yscale("log")

    axes[0].set_ylabel("Planner Solve P95 (ms)")
    suffix = " (log scale)" if use_log_y else ""
    fig.suptitle(f"Planning Solve Time by Worker Count{suffix}", y=1.02)
    fig.tight_layout()

    fig_path = out_dir / "cocoserve_planning_solve_by_workers.png"
    fig.savefig(fig_path, dpi=180, bbox_inches="tight")
    plt.close(fig)
    print(f"[plot] {fig_path}")


def save_online(online_csv: Path, out_dir: Path) -> None:
    df = pd.read_csv(online_csv)
    if "scheduler" not in df.columns:
        df["scheduler"] = "CocoServe"
    numeric = [
        "active_tick_p50_us", "active_tick_p95_us", "active_tick_p99_us",
        "all_tick_p99_us", "mean_active_model_count", "mean_idle_worker_count",
    ]
    for col in numeric:
        df[col] = pd.to_numeric(df[col], errors="coerce")

    rate_order = {"2k": 2, "8k": 8, "16k": 16, "32k": 32}
    df["rate_order"] = df["rate_label"].map(rate_order)
    table = df.sort_values(["scheduler", "dist_type", "rate_order"]).drop(columns=["rate_order"])
    table_path = out_dir / "cocoserve_online_overhead_table.csv"
    table.to_csv(table_path, index=False)
    print(f"[csv]  {table_path}")

    fig, axes = plt.subplots(1, 2, figsize=(11, 4.2), sharey=True)
    for ax, dist in zip(axes, ["poisson", "mmpp"]):
        sub_dist = df[df["dist_type"] == dist].sort_values(["scheduler", "rate_order"])
        for scheduler, sub in sub_dist.groupby("scheduler"):
            sub = sub.sort_values("rate_order")
            ax.plot(
                sub["rate_label"],
                sub["active_tick_p99_us"],
                marker="o",
                linewidth=1.8,
                label=f"{scheduler} P99",
            )
        ax.set_xlabel("Request Rate")
        ax.set_title(dist.upper())
        ax.grid(True, linestyle="--", alpha=0.45)
        ax.legend(fontsize=8)
    axes[0].set_ylabel("Active Tick Latency (us)")
    fig.suptitle("Online Stage Scheduling Overhead (Active Tick P99)", y=1.02)
    fig.tight_layout()

    fig_path = out_dir / "cocoserve_online_overhead.png"
    fig.savefig(fig_path, dpi=180, bbox_inches="tight")
    plt.close(fig)
    print(f"[plot] {fig_path}")


def main() -> int:
    args = parse_args()
    planning = Path(args.planning) if args.planning else latest("planning_overhead_summary_*.csv")
    online = Path(args.online) if args.online else latest("online_overhead_summary_*.csv")
    out_dir = Path(args.out_dir) if args.out_dir else DEFAULT_DIR / "plot"
    out_dir.mkdir(parents=True, exist_ok=True)

    if planning and planning.exists():
        print(f"[input] planning {planning}")
        save_planning(planning, out_dir)
    else:
        print("[warn] no planning summary found", file=sys.stderr)

    if online and online.exists():
        print(f"[input] online {online}")
        save_online(online, out_dir)
    else:
        print("[warn] no online summary found", file=sys.stderr)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
