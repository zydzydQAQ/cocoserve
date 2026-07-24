#!/usr/bin/env python3
"""
Preprocess Azure Functions Invocation Trace to per-second arrival counts.

Reads: inputs/AzureFunctionsInvocationTraceForTwoWeeksJan2021.txt
  Columns: app, func, end_timestamp (seconds), duration (seconds)
  arrival_time = end_timestamp - duration

Writes: inputs/maf_per_second.csv
  One integer per line: number of arrivals in that second.
  Line i (0-indexed) = second i from trace start.
  Gaps (seconds with 0 arrivals) are written as "0".

Usage:
    python3 scripts/gen_per_second_csv.py [--input PATH] [--output PATH]
"""

import argparse
import csv
import sys
from collections import defaultdict


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        '--input',
        default='inputs/AzureFunctionsInvocationTraceForTwoWeeksJan2021.txt',
        help='Path to Azure trace CSV'
    )
    parser.add_argument(
        '--output',
        default='inputs/maf_per_second.csv',
        help='Output per-second count CSV'
    )
    parser.add_argument(
        '--max-seconds', type=int, default=None,
        help='Only output the first N seconds (default: all)'
    )
    args = parser.parse_args()

    print(f"[gen_per_second_csv] Reading {args.input} ...", file=sys.stderr)

    counts: dict[int, int] = defaultdict(int)
    total_rows = 0
    skipped = 0

    with open(args.input, 'r', newline='') as f:
        reader = csv.DictReader(f)
        for row in reader:
            total_rows += 1
            try:
                end_ts   = float(row['end_timestamp'])
                duration = float(row['duration'])
                arrival  = end_ts - duration
                second   = int(arrival)
                if second >= 0:
                    counts[second] += 1
                else:
                    skipped += 1
            except (ValueError, KeyError):
                skipped += 1
                continue

            if total_rows % 200000 == 0:
                print(f"  processed {total_rows:,} rows ...", file=sys.stderr)

    if not counts:
        print("ERROR: no data parsed — check column names", file=sys.stderr)
        sys.exit(1)

    max_second = max(counts)
    total_arrivals = sum(counts.values())
    print(
        f"[gen_per_second_csv] Parsed {total_rows:,} rows, "
        f"skipped {skipped}, "
        f"seconds 0..{max_second} ({max_second/3600:.1f}h), "
        f"total arrivals={total_arrivals:,}, "
        f"mean={total_arrivals/(max_second+1):.2f} arr/s",
        file=sys.stderr
    )

    limit = args.max_seconds if args.max_seconds else (max_second + 1)

    print(f"[gen_per_second_csv] Writing {min(limit, max_second+1)} rows to {args.output} ...", file=sys.stderr)
    with open(args.output, 'w') as f:
        for s in range(min(limit, max_second + 1)):
            f.write(f"{counts.get(s, 0)}\n")

    print(f"[gen_per_second_csv] Done.", file=sys.stderr)


if __name__ == '__main__':
    main()
