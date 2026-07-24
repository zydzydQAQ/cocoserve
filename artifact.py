#!/usr/bin/env python3
"""Single entry point for building and evaluating the CocoServe artifact."""

from __future__ import annotations

import argparse
import csv
import os
from pathlib import Path
import shutil
import subprocess
import sys


ROOT = Path(__file__).resolve().parent


def run(command: list[str], *, env: dict[str, str] | None = None) -> None:
    printable = " ".join(command)
    print(f"\n[artifact] $ {printable}", flush=True)
    subprocess.run(command, cwd=ROOT, env=env, check=True)


def build(build_dir: Path, jobs: int) -> None:
    generator = ["-G", "Ninja"] if shutil.which("ninja") else []
    run(
        [
            "cmake",
            "-S",
            str(ROOT),
            "-B",
            str(build_dir),
            *generator,
            "-DCMAKE_BUILD_TYPE=Release",
        ]
    )
    run(["cmake", "--build", str(build_dir), "--parallel", str(jobs)])


def test(build_dir: Path, jobs: int, skip_build: bool) -> None:
    if not skip_build:
        build(build_dir, jobs)
    run(["ctest", "--test-dir", str(build_dir), "--output-on-failure"])


def quick(build_dir: Path, jobs: int, skip_build: bool) -> None:
    test(build_dir, jobs, skip_build)

    output = ROOT / "results" / "quick" / "comparison.csv"
    output.parent.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env.update(
        {
            "BUILD": str(build_dir),
            "SCHED_IDS": "1 2 3 4",
            "SLEEP_START": "0.25",
            "COMPARISON_OUT": str(output),
        }
    )
    run(
        [
            "bash",
            "scripts/run_benchmark.sh",
            "2",
            "mlu100",
            "1",
            "mlu270",
            "1",
            "250",
            "200",
            "1",
        ],
        env=env,
    )

    with output.open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream))
    expected = {"Clockwork", "Proteus", "Shepherd", "CocoServe"}
    observed = {row["scheduler"] for row in rows}
    if observed != expected:
        raise RuntimeError(
            f"quick evaluation produced {sorted(observed)}, expected {sorted(expected)}"
        )
    if any(int(float(row["total_tasks"])) <= 0 for row in rows):
        raise RuntimeError("quick evaluation contains an empty scheduler result")

    print(f"\n[artifact] Quick evaluation passed. Results: {output}")


def evaluation_environment(build_dir: Path, runs: int) -> dict[str, str]:
    env = os.environ.copy()
    env.update(
        {
            "BUILD": str(build_dir),
            "RUN_NUM": str(runs),
            "N_RUNS": str(runs),
        }
    )
    return env


def evaluate(
    build_dir: Path,
    jobs: int,
    skip_build: bool,
    suites: list[str],
    runs: int,
) -> None:
    if not skip_build:
        build(build_dir, jobs)
    env = evaluation_environment(build_dir, runs)

    commands: dict[str, list[list[str]]] = {
        "core": [
            [
                "bash",
                "scripts/run_trace_benchmark_poisson.sh",
                "2",
                "mlu100",
                "3",
                "mlu270",
                "2",
                str(runs),
                "250",
            ],
            [
                "bash",
                "scripts/run_trace_benchmark_mmpp.sh",
                "2",
                "mlu100",
                "3",
                "mlu270",
                "2",
                str(runs),
                "250",
            ],
        ],
        "slo": [["bash", "scripts/run_slo_sweep.sh"]],
        "dataplane": [["bash", "scripts/run_benefit_dataplane.sh"]],
        "controlplane": [["bash", "scripts/run_benefit_controlplane.sh"]],
        "ilp": [
            [
                "bash",
                "scripts/run_trace_ilp_comparison_poisson.sh",
                "2",
                "mlu100",
                "3",
                "mlu270",
                "2",
                str(runs),
                "250",
            ]
        ],
        "scalability": [["bash", "scripts/run_scalability_slo_goodput.sh"]],
        "overhead": [
            ["bash", "scripts/run_cocoserve_planning_overhead.sh"],
            ["bash", "scripts/run_cocoserve_online_overhead.sh"],
        ],
        "sensitivity": [["bash", "scripts/run_cocoserve_sensitivity.sh"]],
    }

    expanded = list(commands) if "all" in suites else suites
    for suite in expanded:
        for command in commands[suite]:
            run(command, env=env)

    print("\n[artifact] Evaluation completed. Raw results are under outputs/.")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Build, test, and evaluate the CocoServe artifact."
    )
    parser.add_argument("--build-dir", default="build", help="CMake build directory")
    parser.add_argument(
        "--jobs",
        type=int,
        default=max(1, min(8, os.cpu_count() or 1)),
        help="parallel build jobs",
    )

    subparsers = parser.add_subparsers(dest="command", required=True)
    subparsers.add_parser("build", help="configure and compile CocoServe")

    test_parser = subparsers.add_parser("test", help="run all automated tests")
    test_parser.add_argument("--skip-build", action="store_true")

    quick_parser = subparsers.add_parser(
        "quick", help="run tests and a four-scheduler smoke evaluation"
    )
    quick_parser.add_argument("--skip-build", action="store_true")

    eval_parser = subparsers.add_parser("eval", help="run paper evaluation suites")
    eval_parser.add_argument("--skip-build", action="store_true")
    eval_parser.add_argument(
        "--suite",
        action="append",
        choices=[
            "all",
            "core",
            "slo",
            "dataplane",
            "controlplane",
            "ilp",
            "scalability",
            "overhead",
            "sensitivity",
        ],
        help="suite to run; repeat for multiple suites (default: core)",
    )
    eval_parser.add_argument(
        "--runs", type=int, default=5, help="repetitions per configuration"
    )

    subparsers.add_parser(
        "plot-reference", help="regenerate plots from bundled reference CSV files"
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    build_dir = (ROOT / args.build_dir).resolve()

    if args.command == "build":
        build(build_dir, args.jobs)
    elif args.command == "test":
        test(build_dir, args.jobs, args.skip_build)
    elif args.command == "quick":
        quick(build_dir, args.jobs, args.skip_build)
    elif args.command == "eval":
        if args.runs < 1:
            raise ValueError("--runs must be at least 1")
        evaluate(
            build_dir,
            args.jobs,
            args.skip_build,
            args.suite or ["core"],
            args.runs,
        )
    elif args.command == "plot-reference":
        run([sys.executable, "scripts/plot_reference_results.py"])
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (subprocess.CalledProcessError, RuntimeError, ValueError) as error:
        print(f"\n[artifact] ERROR: {error}", file=sys.stderr)
        raise SystemExit(1)
