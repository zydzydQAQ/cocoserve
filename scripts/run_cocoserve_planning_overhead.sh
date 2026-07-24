#!/usr/bin/env bash
# Run CocoServe planning-stage overhead benchmark.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR/.."

BUILD="${BUILD:-./build}"
PROFILER="${PROFILER:-config/profiler.csv}"
SLO_MS="${SLO_MS:-250}"
RUN_NUM="${RUN_NUM:-100}"
QUEUE_DEPTH="${QUEUE_DEPTH:-64}"
PLANNER_PERIOD_MS="${PLANNER_PERIOD_MS:-200}"
PLANNERS="${PLANNERS:-distance herd}"
M_VALUES="${M_VALUES:-2 4 8 12 16 20}"
W_VALUES="${W_VALUES:-2 5 10 20}"

OUT_DIR="${OUT_DIR:-outputs/${SLO_MS}/overhead}"
mkdir -p "$OUT_DIR"

TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
RAW_CSV="${RAW_CSV:-${OUT_DIR}/planning_overhead_raw_${TIMESTAMP}.csv}"
SUMMARY_CSV="${SUMMARY_CSV:-${OUT_DIR}/planning_overhead_summary_${TIMESTAMP}.csv}"

BIN="${BUILD}/cocoserve_planner_overhead_benchmark"
if [[ ! -x "$BIN" ]]; then
    echo "[planning_overhead] ERROR: $BIN not found. Build cocoserve_planner_overhead_benchmark first." >&2
    exit 1
fi

echo "================================================================"
echo "  CocoServe planning overhead"
echo "  RUN_NUM=${RUN_NUM} SLO=${SLO_MS}ms queue_depth=${QUEUE_DEPTH}"
echo "  Planners: ${PLANNERS}"
echo "  M: ${M_VALUES}"
echo "  W: ${W_VALUES}"
echo "  Raw CSV: ${RAW_CSV}"
echo "================================================================"

first=true
for PLANNER in $PLANNERS; do
    for M in $M_VALUES; do
        for W in $W_VALUES; do
            echo "[planning_overhead] planner=${PLANNER} M=${M} W=${W} runs=${RUN_NUM}"
            args=(
                --profiler "$PROFILER"
                --planner "$PLANNER"
                --M "$M"
                --W "$W"
                --runs "$RUN_NUM"
                --queue-depth "$QUEUE_DEPTH"
                --slo-ms "$SLO_MS"
                --planner-period-ms "$PLANNER_PERIOD_MS"
            )
            if [[ "$first" == true ]]; then
                "$BIN" --csv-header "${args[@]}" > "$RAW_CSV"
                first=false
            else
                "$BIN" "${args[@]}" >> "$RAW_CSV"
            fi
        done
    done
done

python3 - "$RAW_CSV" "$SUMMARY_CSV" <<'PY'
import csv
import math
import sys
from collections import defaultdict

raw_path, summary_path = sys.argv[1], sys.argv[2]

def pct(values, percentile):
    if not values:
        return 0.0
    values = sorted(values)
    if len(values) == 1:
        return values[0]
    rank = (percentile / 100.0) * (len(values) - 1)
    lo = math.floor(rank)
    hi = math.ceil(rank)
    if lo == hi:
        return values[lo]
    return values[lo] + (values[hi] - values[lo]) * (rank - lo)

groups = defaultdict(list)
with open(raw_path, newline="") as f:
    reader = csv.DictReader(f)
    for row in reader:
        groups[(row["planner"], row["M"], row["W"])].append(row)

fields = [
    "planner", "M", "W", "runs",
    "solve_p50_ms", "solve_p95_ms", "solve_p99_ms", "solve_max_ms",
    "cpu_time_total_ms", "cpu_occupancy_pct", "duty_cycle_p95_pct",
    "status_ok_count",
]
with open(summary_path, "w", newline="") as f:
    writer = csv.DictWriter(f, fieldnames=fields)
    writer.writeheader()
    planner_order = {"distance": 0, "herd": 1}
    for key in sorted(groups, key=lambda x: (planner_order.get(x[0], 99), int(x[1]), int(x[2]))):
        rows = groups[key]
        solve = [float(r["solve_wall_ms"]) for r in rows]
        cpu = [float(r["solve_cpu_ms"]) for r in rows]
        duty = [float(r["duty_cycle_pct"]) for r in rows]
        total_wall = sum(solve)
        total_cpu = sum(cpu)
        writer.writerow({
            "planner": key[0],
            "M": key[1],
            "W": key[2],
            "runs": len(rows),
            "solve_p50_ms": f"{pct(solve, 50):.3f}",
            "solve_p95_ms": f"{pct(solve, 95):.3f}",
            "solve_p99_ms": f"{pct(solve, 99):.3f}",
            "solve_max_ms": f"{max(solve):.3f}" if solve else "0.000",
            "cpu_time_total_ms": f"{total_cpu:.3f}",
            "cpu_occupancy_pct": f"{(total_cpu / total_wall * 100.0):.3f}" if total_wall > 0 else "0.000",
            "duty_cycle_p95_pct": f"{pct(duty, 95):.3f}",
            "status_ok_count": sum(1 for r in rows if r.get("status") == "ok"),
        })
PY

echo "================================================================"
echo "  Done"
echo "  Raw CSV:     ${RAW_CSV}"
echo "  Summary CSV: ${SUMMARY_CSV}"
echo "================================================================"
