#!/usr/bin/env python3
"""
Run the SLO-aware ILP scaling experiment and generate a Markdown report.

The script intentionally uses only the Python standard library. It builds the
standalone C++ benchmark target, runs the requested sweep, writes raw CSV rows,
and aggregates median/P95 solve-time summaries for the report.
"""

import argparse
import csv
import io
import math
import shutil
import statistics
import subprocess
import sys
from collections import defaultdict
from datetime import datetime
from pathlib import Path, PurePosixPath


CSV_FIELDS = [
    "sweep",
    "scale_value",
    "formulation",
    "M",
    "W",
    "R",
    "window_ms",
    "slot_ms",
    "repetition",
    "variables",
    "constraints",
    "nonzeros",
    "build_ms",
    "solve_ms",
    "total_ms",
    "status",
    "objective",
]

BASE_CONFIG = {
    "M": 4,
    "W": 8,
    "R": 200,
    "window_ms": 200,
    "slot_ms": 10,
}

QUICK_SWEEPS = [
    ("request", "R", [50, 100, 200, 400]),
    ("worker", "W", [4, 8, 16, 32]),
    ("model", "M", [2, 4, 8, 12]),
    ("window", "window_ms", [100, 200, 500]),
]

SMOKE_BASE_CONFIG = {
    "M": 2,
    "W": 2,
    "R": 20,
    "window_ms": 100,
    "slot_ms": 10,
}

SMOKE_SWEEPS = [
    ("request", "R", [20]),
]

FORMULATIONS = ["slo", "planner"]
ACCEPTED_STATUSES = {"Optimal", "ObjectiveBound", "ObjectiveTarget"}


def repo_root() -> Path:
    return Path(__file__).resolve().parents[1]


def executable_path(build_dir: Path) -> Path:
    plain = build_dir / "slo_ilp_scaling_benchmark"
    exe = build_dir / "slo_ilp_scaling_benchmark.exe"
    if plain.exists():
        return plain
    if exe.exists():
        return exe
    return plain


def docker_prefix(root: Path, image: str, container_root: str) -> list:
    return [
        "docker",
        "run",
        "--rm",
        "-v",
        f"{root}:{container_root}",
        "-w",
        container_root,
        image,
    ]


def to_container_path(path: Path, root: Path, container_root: str) -> str:
    resolved = path.resolve()
    try:
        rel = resolved.relative_to(root.resolve())
    except ValueError:
        return str(path)
    return str(PurePosixPath(container_root) / PurePosixPath(rel.as_posix()))


def build_target(build_dir: Path, root: Path, docker_image: str,
                 container_root: str) -> None:
    if docker_image:
        container_build_dir = to_container_path(build_dir, root, container_root)
        cmd = docker_prefix(root, docker_image, container_root) + [
            "cmake",
            "--build",
            container_build_dir,
            "--target",
            "slo_ilp_scaling_benchmark",
        ]
    else:
        if shutil.which("cmake") is None:
            raise RuntimeError(
                "cmake was not found on PATH. Run inside the project Docker image "
                "with --docker-image 60657598e104, or build the target manually."
            )
        cmd = ["cmake", "--build", str(build_dir), "--target", "slo_ilp_scaling_benchmark"]
    print("[build]", " ".join(cmd))
    subprocess.run(cmd, check=True)


def parse_benchmark_row(stdout: str) -> dict:
    lines = [line.strip() for line in stdout.splitlines() if line.strip()]
    if not lines:
        raise RuntimeError("benchmark produced no CSV output")
    line = lines[-1]
    reader = csv.DictReader(io.StringIO(",".join(CSV_FIELDS) + "\n" + line + "\n"))
    rows = list(reader)
    if len(rows) != 1:
        raise RuntimeError("could not parse benchmark CSV row: " + line)
    return rows[0]


def run_benchmark(exe: Path, profiler: Path, root: Path, docker_image: str,
                  container_root: str, formulation: str, sweep: str,
                  scale_value: int, config: dict, repetition: int,
                  time_limit_sec: float, planner_g: int) -> dict:
    exe_arg = str(exe)
    profiler_arg = str(profiler)
    if docker_image:
        exe_arg = to_container_path(exe, root, container_root)
        profiler_arg = to_container_path(profiler, root, container_root)
    inner_cmd = [
        exe_arg,
        "--formulation", formulation,
        "--profiler", profiler_arg,
        "--sweep", sweep,
        "--scale-value", str(scale_value),
        "--M", str(config["M"]),
        "--W", str(config["W"]),
        "--R", str(config["R"]),
        "--window-ms", str(config["window_ms"]),
        "--slot-ms", str(config["slot_ms"]),
        "--G", str(planner_g),
        "--repetition", str(repetition),
        "--time-limit-sec", str(time_limit_sec),
    ]
    cmd = inner_cmd
    if docker_image:
        cmd = docker_prefix(root, docker_image, container_root) + inner_cmd
    completed = subprocess.run(
        cmd,
        check=True,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if completed.stderr.strip():
        print(completed.stderr.strip(), file=sys.stderr)
    return parse_benchmark_row(completed.stdout)


def to_float(row: dict, key: str) -> float:
    try:
        return float(row[key])
    except (KeyError, TypeError, ValueError):
        return 0.0


def to_int(row: dict, key: str) -> int:
    try:
        return int(float(row[key]))
    except (KeyError, TypeError, ValueError):
        return 0


def percentile_nearest(values, percentile: float) -> float:
    vals = sorted(values)
    if not vals:
        return 0.0
    idx = max(0, math.ceil(percentile * len(vals)) - 1)
    idx = min(idx, len(vals) - 1)
    return vals[idx]


def summarize(rows):
    grouped = defaultdict(list)
    for row in rows:
        grouped[(row["sweep"], int(row["scale_value"]), row["formulation"])].append(row)

    summary = []
    for (sweep, scale, formulation), items in sorted(grouped.items()):
        solve = [to_float(item, "solve_ms") for item in items]
        build = [to_float(item, "build_ms") for item in items]
        variables = [to_int(item, "variables") for item in items]
        constraints = [to_int(item, "constraints") for item in items]
        nonzeros = [to_int(item, "nonzeros") for item in items]
        statuses = [item["status"] for item in items]
        summary.append({
            "sweep": sweep,
            "scale": scale,
            "formulation": formulation,
            "runs": len(items),
            "variables_med": int(statistics.median(variables)) if variables else 0,
            "constraints_med": int(statistics.median(constraints)) if constraints else 0,
            "nonzeros_med": int(statistics.median(nonzeros)) if nonzeros else 0,
            "build_med": statistics.median(build) if build else 0.0,
            "solve_med": statistics.median(solve) if solve else 0.0,
            "solve_p95": percentile_nearest(solve, 0.95),
            "timeouts": sum(1 for status in statuses if status == "TimeLimit"),
            "nonoptimal": sum(1 for status in statuses if status not in ACCEPTED_STATUSES),
        })
    return summary


def markdown_table(items) -> str:
    header = (
        "| scale | formulation | vars med | constraints med | nnz med | "
        "build med (ms) | solve med (ms) | solve p95 (ms) | timeouts | non-opt |\n"
        "|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|\n"
    )
    lines = []
    for item in items:
        lines.append(
            "| {scale} | {formulation} | {variables_med} | {constraints_med} | "
            "{nonzeros_med} | {build_med:.3f} | {solve_med:.3f} | "
            "{solve_p95:.3f} | {timeouts} | {nonoptimal} |".format(**item)
        )
    return header + "\n".join(lines) + "\n"


def find_ratio(summary, sweep: str, formulation: str, metric: str) -> str:
    items = [item for item in summary
             if item["sweep"] == sweep and item["formulation"] == formulation]
    items.sort(key=lambda item: item["scale"])
    if len(items) < 2:
        return "n/a"
    first = items[0][metric]
    last = items[-1][metric]
    if first <= 0:
        return "n/a"
    return f"{last / first:.2f}x"


def write_report(report_path: Path, raw_csv_path: Path, args, summary) -> None:
    by_sweep = defaultdict(list)
    for item in summary:
        by_sweep[item["sweep"]].append(item)
    for items in by_sweep.values():
        items.sort(key=lambda item: (item["scale"], item["formulation"]))

    slo_req_vars = find_ratio(summary, "request", "SloAwareOracle", "variables_med")
    planner_req_vars = find_ratio(summary, "request", "CocoServePlanner", "variables_med")
    slo_req_solve = find_ratio(summary, "request", "SloAwareOracle", "solve_med")
    planner_req_solve = find_ratio(summary, "request", "CocoServePlanner", "solve_med")

    lines = []
    lines.append("# SLO-Aware ILP Solve-Time Scaling Report\n")
    lines.append("## Experiment Settings\n")
    lines.append(f"- Mode: `{args.mode}`")
    lines.append(f"- Repeats per point: `{args.repeats}`")
    lines.append(f"- HiGHS time limit per solve: `{args.time_limit_sec}` seconds")
    lines.append(f"- Profiler: `{args.profiler}`")
    lines.append("- CocoServePlanner groups: `G=W` by default, or `G=--planner-g` when set.")
    if args.docker_image:
        lines.append(f"- Docker image: `{args.docker_image}`")
    lines.append(f"- Raw CSV: `{raw_csv_path}`")
    lines.append("- Workload: deterministic bursty snapshot with 70% of requests in the first 20% of the window.")
    lines.append("- Worker mix: approximately 60% `mlu100`, remainder `mlu270`.\n")

    for sweep in ["request", "worker", "model", "window"]:
        if sweep not in by_sweep:
            continue
        lines.append(f"## {sweep.capitalize()} Sweep\n")
        lines.append(markdown_table(by_sweep[sweep]))

    lines.append("## Interpretation\n")
    lines.append(
        "- The SLO-aware oracle directly optimizes request-level deadline satisfaction, "
        "but its variable space includes requests, workers, start-time slots, batch choices, "
        "and feasible request-batch assignment pairs."
    )
    lines.append(
        "- The CocoServe planner ILP is decoupled from request count and time slots; it "
        "depends mainly on active models, heterogeneous device types, workers, and groups."
    )
    lines.append(
        f"- In the request sweep, SloAwareOracle variables changed by `{slo_req_vars}` "
        f"and median solve time by `{slo_req_solve}`, while CocoServePlanner variables "
        f"changed by `{planner_req_vars}` and median solve time by `{planner_req_solve}`."
    )
    lines.append(
        "- This supports the two-stage design rationale: keep the control-plane ILP as a "
        "tractable max-min capacity planner, and enforce request-level SLO feasibility, "
        "urgency, and batching decisions in the online data plane.\n"
    )

    report_path.write_text("\n".join(lines), encoding="utf-8")


def main() -> int:
    root = repo_root()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=["smoke", "quick"], default="quick")
    parser.add_argument("--repeats", type=int, default=None)
    parser.add_argument("--time-limit-sec", type=float, default=None)
    parser.add_argument("--build-dir", default=str(root / "build"))
    parser.add_argument("--profiler", default=str(root / "config" / "profiler_het.csv"))
    parser.add_argument("--output-root", default=str(root / "outputs" / "slo_ilp_scaling"))
    parser.add_argument("--docker-image", default="")
    parser.add_argument("--container-root", default="/2026-code/xxb/cocoserve")
    parser.add_argument(
        "--planner-g",
        type=int,
        default=0,
        help="CocoServePlanner group count. 0 means use G=W for each sweep point.",
    )
    parser.add_argument("--skip-build", action="store_true")
    args = parser.parse_args()

    if args.repeats is None:
        args.repeats = 1 if args.mode == "smoke" else 3
    if args.time_limit_sec is None:
        args.time_limit_sec = 2.0 if args.mode == "smoke" else 10.0

    build_dir = Path(args.build_dir)
    profiler = Path(args.profiler)
    output_root = Path(args.output_root)
    timestamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    out_dir = output_root / timestamp
    out_dir.mkdir(parents=True, exist_ok=True)
    raw_csv_path = out_dir / "raw.csv"
    report_path = out_dir / "report.md"

    if not args.skip_build:
        build_target(build_dir, root, args.docker_image, args.container_root)
    exe = executable_path(build_dir)
    if not exe.exists():
        raise FileNotFoundError(f"benchmark executable not found: {exe}")

    sweeps = SMOKE_SWEEPS if args.mode == "smoke" else QUICK_SWEEPS
    base_config = SMOKE_BASE_CONFIG if args.mode == "smoke" else BASE_CONFIG

    rows = []
    with raw_csv_path.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=CSV_FIELDS)
        writer.writeheader()
        for sweep_name, scale_key, values in sweeps:
            for value in values:
                config = dict(base_config)
                config[scale_key] = value
                for repetition in range(args.repeats):
                    for formulation in FORMULATIONS:
                        print(
                            f"[run] sweep={sweep_name} {scale_key}={value} "
                            f"formulation={formulation} rep={repetition}"
                        )
                        row = run_benchmark(
                            exe=exe,
                            profiler=profiler,
                            root=root,
                            docker_image=args.docker_image,
                            container_root=args.container_root,
                            formulation=formulation,
                            sweep=sweep_name,
                            scale_value=value,
                            config=config,
                            repetition=repetition,
                            time_limit_sec=args.time_limit_sec,
                            planner_g=args.planner_g,
                        )
                        rows.append(row)
                        writer.writerow(row)
                        f.flush()

    summary = summarize(rows)
    write_report(report_path, raw_csv_path, args, summary)

    print(f"[done] raw csv: {raw_csv_path}")
    print(f"[done] report : {report_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
