#!/usr/bin/env python3
"""
scripts/gen_two_stream_workload.py

Generates per-second arrival-count CSVs for the two-stream ablation experiment
(analogous to SHEPHERD Figure 11(a)).

Stream A  — resnet18_v1  (low-latency, bursty):
  Periodic bursts of BURST_SIZE requests every BURST_PERIOD_MS ms.
  Per-second count: number of bursts that land within each 1-second window
  multiplied by BURST_SIZE.  A burst lands at t = BURST_OFFSET_MS,
  BURST_OFFSET_MS + BURST_PERIOD_MS, ... (ms from experiment start).

Stream B  — resnet152_v2  (high-latency, stable):
  Individual requests arriving at 1 ms intervals → STABLE_RPS requests/s.

Outputs (one integer per line, representing requests arriving in that second):
  inputs/two_stream_A.csv   — Stream A per-second counts
  inputs/two_stream_B.csv   — Stream B per-second counts

Usage:
  python3 scripts/gen_two_stream_workload.py [--duration SECONDS]
                                              [--burst-size N]
                                              [--burst-period-ms MS]
                                              [--stable-rps N]
                                              [--output-dir DIR]
"""

import argparse
import math
import os


def gen_stream_a(duration_s: int, burst_size: int, burst_period_ms: int,
                 burst_offset_ms: int = 5) -> list[int]:
    """Return per-second request counts for bursty Stream A."""
    counts = [0] * duration_s
    t_ms = burst_offset_ms
    end_ms = duration_s * 1000
    while t_ms < end_ms:
        second = t_ms // 1000
        if second < duration_s:
            counts[second] += burst_size
        t_ms += burst_period_ms
    return counts


def gen_stream_b(duration_s: int, stable_rps: int) -> list[int]:
    """Return per-second request counts for stable Stream B."""
    return [stable_rps] * duration_s


def write_csv(path: str, counts: list[int]) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        for c in counts:
            f.write(f"{c}\n")
    print(f"  Written: {path}  ({len(counts)} seconds, "
          f"total={sum(counts):,} requests)")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Generate two-stream workload CSVs for CocoServe ablation")
    parser.add_argument("--duration", type=int, default=120,
                        help="Experiment duration in seconds (default: 120)")
    parser.add_argument("--burst-size", type=int, default=64,
                        help="Requests per burst for Stream A (default: 64)")
    parser.add_argument("--burst-period-ms", type=int, default=120,
                        help="Burst inter-arrival period for Stream A in ms "
                             "(default: 120)")
    parser.add_argument("--stable-rps", type=int, default=200,
                        help="Stable arrival rate for Stream B in req/s "
                             "(default: 200; 1 req/5ms keeps single worker busy)")
    parser.add_argument("--output-dir", type=str,
                        default=os.path.join(
                            os.path.dirname(__file__), "..", "inputs"),
                        help="Output directory (default: inputs/)")
    args = parser.parse_args()

    out = os.path.normpath(args.output_dir)

    print("=== Two-Stream Workload Generator ===")
    print(f"  Duration      : {args.duration} s")
    print(f"  Stream A      : resnet18_v1  burst_size={args.burst_size}  "
          f"period={args.burst_period_ms}ms  "
          f"(~{args.burst_size * 1000 // args.burst_period_ms} req/s avg)")
    print(f"  Stream B      : resnet152_v2  stable_rps={args.stable_rps}")

    a_counts = gen_stream_a(args.duration, args.burst_size,
                            args.burst_period_ms)
    b_counts = gen_stream_b(args.duration, args.stable_rps)

    write_csv(os.path.join(out, "two_stream_A.csv"), a_counts)
    write_csv(os.path.join(out, "two_stream_B.csv"), b_counts)

    print()
    print("Stream A per-second stats:")
    nonzero = [c for c in a_counts if c > 0]
    print(f"  Seconds with arrivals : {len(nonzero)}/{args.duration}")
    print(f"  Min/Max burst/s       : {min(nonzero) if nonzero else 0}"
          f" / {max(a_counts)}")
    print("Done.")


if __name__ == "__main__":
    main()
