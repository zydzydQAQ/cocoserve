#!/usr/bin/env python3
"""
Generate MAF-stable (Poisson) and MAF-bursty (MMPP) per-second arrival CSVs
following the methodology in:

  Shepherd: Serving DNNs in the Wild (NSDI '23, Zhang et al.)

The paper uses Microsoft's Azure Functions trace as the base workload.
Per-minute request counts from the trace define the mean arrival rate for
each minute.  Within each minute, arrivals are generated at per-second
granularity using either:

  MAF-stable : Poisson(lambda_m) — moderate variance, predictable
  MAF-bursty : MMPP(lambda_H, lambda_L) — high variance, bursty

Key fix vs. the old on-off MMPP model: lambda_L = 0.25 * mean (not 0),
which eliminates idle zero-task seconds while preserving burstiness.

Outputs:
  inputs/generated_workloads/poisson/maf_peak30_{2k,4k,8k,16k,32k,64k,128k}.csv
  inputs/generated_workloads/mmpp/maf_peak30_{2k,4k,8k,16k,32k,64k,128k}.csv

Each file has exactly SECONDS_PER_FILE (30) integer lines — one per second.

Usage:
  cd /path/to/cocoserve
  python3 scripts/gen_maf_workloads.py [--input PATH] [--seconds N] [--seed S]
"""

import argparse
import csv
import math
import os
import sys
from collections import defaultdict

import numpy as np


# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------

SECONDS_PER_FILE = 30          # lines per output CSV
SEED             = 42          # for reproducibility

# Target rates (req/s) → file suffix
RATES = [
    (2_000,  "2k"),
    (4_000,  "4k"),
    (8_000,  "8k"),
    (16_000, "16k"),
    (32_000, "32k"),
    (64_000, "64k"),
    (128_000, "128k"),
]

# MMPP two-state parameters (relative to mean rate)
MMPP_LAMBDA_H_MULT = 3.00   # high-state rate  = 3.0 × mean
MMPP_LAMBDA_L_MULT = 0.25   # low-state rate   = 0.25 × mean  (NO zeros)
#
# Steady-state: p_H * lambda_H + (1-p_H) * lambda_L = mean
#   p_H = (mean - lambda_L) / (lambda_H - lambda_L)
#       = (1 - 0.25) / (3.0 - 0.25) = 0.75 / 2.75 ≈ 0.2727
#
# Mean sojourn in H = 5 s  →  p_H_to_L = 1/5 = 0.20 per second
# Mean sojourn in L ≈ 13 s →  p_L_to_H = p_H * p_H_to_L / (1 - p_H) ≈ 0.075
MMPP_SOJOURN_H_S   = 5.0    # mean seconds in HIGH state before switching to LOW


# ---------------------------------------------------------------------------
# Step 1: Parse Azure 2021 trace → per-minute counts
# ---------------------------------------------------------------------------

def load_per_minute(trace_path: str) -> list[int]:
    """Return per-minute arrival counts from the Azure 2021 invocation trace.

    The trace has columns: app, func, end_timestamp (s), duration (s).
    arrival_time = end_timestamp - duration.
    """
    print(f"[gen_maf_workloads] Parsing {trace_path} ...", file=sys.stderr)
    counts_s: dict[int, int] = defaultdict(int)
    total_rows = skipped = 0

    with open(trace_path, newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            total_rows += 1
            try:
                arrival = float(row["end_timestamp"]) - float(row["duration"])
                s = int(arrival)
                if s >= 0:
                    counts_s[s] += 1
                else:
                    skipped += 1
            except (ValueError, KeyError):
                skipped += 1
            if total_rows % 500_000 == 0:
                print(f"  ... {total_rows:,} rows", file=sys.stderr)

    max_s   = max(counts_s)
    counts_m: dict[int, int] = defaultdict(int)
    for s, c in counts_s.items():
        counts_m[s // 60] += c

    max_m = max(counts_m)
    vals_m = [counts_m.get(i, 0) for i in range(max_m + 1)]

    peak_m    = max(vals_m)
    peak_idx  = vals_m.index(peak_m)
    mean_rate = peak_m / 60.0

    print(
        f"[gen_maf_workloads] Parsed {total_rows:,} rows, skipped {skipped}. "
        f"Trace = {max_s}s ({max_s/3600:.1f}h). "
        f"Peak minute: {peak_m} arr/min ({mean_rate:.1f}/s) at minute {peak_idx}.",
        file=sys.stderr,
    )
    return vals_m, peak_idx, mean_rate


# ---------------------------------------------------------------------------
# Step 2: Extract a window of per-minute rates centred on the peak
# ---------------------------------------------------------------------------

def extract_peak_window(vals_m: list[int], peak_idx: int,
                        n_minutes: int) -> list[int]:
    """Return n_minutes of per-minute counts centred on peak_idx."""
    half = n_minutes // 2
    start = max(0, peak_idx - half)
    end   = min(len(vals_m), start + n_minutes)
    start = max(0, end - n_minutes)   # re-adjust if we hit the end boundary
    window = vals_m[start:end]
    # Pad with zeros if trace is shorter than requested window
    if len(window) < n_minutes:
        window = window + [0] * (n_minutes - len(window))
    return window


# ---------------------------------------------------------------------------
# Step 3a: MAF-stable — Poisson within each minute
# ---------------------------------------------------------------------------

def gen_stable(minute_rates_per_s: list[float],
               rng: np.random.Generator) -> list[int]:
    """Generate one per-second count per minute using Poisson sampling."""
    counts: list[int] = []
    for lam in minute_rates_per_s:
        # Draw 60 per-second samples for this minute, take what we need
        for _ in range(60):
            counts.append(int(rng.poisson(lam)))
    return counts


# ---------------------------------------------------------------------------
# Step 3b: MAF-bursty — MMPP within each minute
# ---------------------------------------------------------------------------

def gen_bursty(minute_rates_per_s: list[float],
               rng: np.random.Generator) -> list[int]:
    """Generate per-second counts using a 2-state MMPP within each minute.

    Parameters are re-derived for each minute's mean rate, guaranteeing that
    lambda_L = 0.25 * mean > 0 at any positive rate (no idle seconds).
    The Markov chain state is carried across minutes for temporal continuity.
    """
    lh_mult = MMPP_LAMBDA_H_MULT
    ll_mult = MMPP_LAMBDA_L_MULT
    p_h_to_l = 1.0 / MMPP_SOJOURN_H_S        # prob of H→L per second

    # Steady-state p_H = (1 - ll_mult) / (lh_mult - ll_mult)
    p_h_ss = (1.0 - ll_mult) / (lh_mult - ll_mult)
    p_l_to_h = p_h_ss * p_h_to_l / (1.0 - p_h_ss)

    # Start in steady-state
    in_high = rng.random() < p_h_ss

    counts: list[int] = []
    for lam in minute_rates_per_s:
        if lam <= 0:
            counts.extend([0] * 60)
            continue
        lambda_H = lh_mult * lam
        lambda_L = ll_mult * lam       # always > 0 for lam > 0
        for _ in range(60):
            cur_lam = lambda_H if in_high else lambda_L
            counts.append(int(rng.poisson(cur_lam)))
            # State transition
            if in_high:
                if rng.random() < p_h_to_l:
                    in_high = False
            else:
                if rng.random() < p_l_to_h:
                    in_high = True

    return counts


# ---------------------------------------------------------------------------
# Step 4: Write CSV
# ---------------------------------------------------------------------------

def write_csv(path: str, counts: list[int]) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        for c in counts:
            f.write(f"{c}\n")


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--input",
        default="inputs/AzureFunctionsInvocationTraceForTwoWeeksJan2021.txt",
        help="Path to Azure 2021 trace (default: %(default)s)",
    )
    parser.add_argument(
        "--seconds", type=int, default=SECONDS_PER_FILE,
        help="Number of per-second lines per output CSV (default: %(default)s)",
    )
    parser.add_argument(
        "--seed", type=int, default=SEED,
        help="Random seed for reproducibility (default: %(default)s)",
    )
    args = parser.parse_args()

    n_seconds     = args.seconds
    # Generate MMPP_GEN_MULT × n_seconds and pick the best window — avoids
    # post-hoc normalization inflating individual bursts when the short sample
    # path happens to be mostly in the L state.
    MMPP_GEN_MULT = 20

    # Parse trace — only needed to establish realistic peak-rate anchor.
    vals_m, peak_idx, peak_rate_per_s = load_per_minute(args.input)

    for target_rate, label in RATES:
        rng = np.random.default_rng(args.seed)   # fresh, reproducible RNG per rate

        # --- MAF-stable (Poisson): i.i.d. per second, take first n_seconds ---
        stable_rates = [float(target_rate)] * math.ceil(n_seconds / 60)
        stable_full  = gen_stable(stable_rates, rng)
        stable_30    = stable_full[:n_seconds]

        # --- MAF-bursty (MMPP): generate 20× length, pick best window ---
        gen_seconds  = n_seconds * MMPP_GEN_MULT
        bursty_rates = [float(target_rate)] * math.ceil(gen_seconds / 60)
        rng          = np.random.default_rng(args.seed)   # same seed → reproducible
        bursty_full  = gen_bursty(bursty_rates, rng)

        # Slide a n_seconds window; pick the one whose total is closest to target
        target_total = target_rate * n_seconds
        best_diff    = float("inf")
        best_start   = 0
        window_sums  = []
        for i in range(len(bursty_full) - n_seconds + 1):
            ws = sum(bursty_full[i : i + n_seconds])
            window_sums.append(ws)
            if abs(ws - target_total) < best_diff:
                best_diff  = abs(ws - target_total)
                best_start = i
        bursty_30 = bursty_full[best_start : best_start + n_seconds]

        # Diagnostic
        s_mean = sum(stable_30) / n_seconds
        b_mean = sum(bursty_30) / n_seconds
        b_cv   = (
            float(np.std(bursty_30)) / b_mean if b_mean > 0 else 0.0
        )
        print(
            f"[gen_maf_workloads] {label:>4s}  "
            f"stable: mean={s_mean:.0f}/s  sum={sum(stable_30):,}  |  "
            f"bursty: mean={b_mean:.0f}/s  sum={sum(bursty_30):,}  "
            f"CV={b_cv:.2f}  zeros={stable_30.count(0)+bursty_30.count(0)}"
            f"(b={bursty_30.count(0)})",
            file=sys.stderr,
        )

        poisson_path = f"inputs/generated_workloads/poisson/maf_peak30_{label}.csv"
        mmpp_path    = f"inputs/generated_workloads/mmpp/maf_peak30_{label}.csv"
        write_csv(poisson_path, stable_30)
        write_csv(mmpp_path,    bursty_30)
        print(
            f"  Wrote {poisson_path}  and  {mmpp_path}",
            file=sys.stderr,
        )

    print("[gen_maf_workloads] Done.", file=sys.stderr)


if __name__ == "__main__":
    main()
