# Notes for Artifact Evaluation

This document maps CocoServe's evaluation claims to executable artifact
commands and expected results. All commands are run from the repository root
or inside the provided Docker image.

## Artifact claims

### A1. Functional correctness

**Claim.** The profiler, queues, worker registry, baseline schedulers,
CocoServe scheduler, metrics path, and networked end-to-end workflow operate
correctly.

**Command.**

```bash
python3 artifact.py test
```

**Expected result.** CTest reports 10/10 passing tests. `test_e2e` starts an
in-process server and worker and validates burst, Poisson, and MMPP client
paths. `test_external_runner` validates the real-backend process contract.

### A2. End-to-end performance and latency

**Claim.** Under moderate and high offered load, CocoServe converts batching
slack into more on-time completions than the three main baselines. Successful
request latency must be interpreted jointly with goodput.

**Command.**

```bash
python3 artifact.py eval --suite core --runs 5
```

**Reference results.**

- At 240,031 offered requests, CocoServe completes 141,836 within the SLO,
  versus 105,806 for Clockwork, 105,593 for Shepherd, and 56,345 for Proteus.
- CocoServe's successful-request P50/P95/P99 latency is approximately
  55.7/167.9/226.4 ms in the bundled comparison.

See `results/reference/performance_success_count.csv` and
`results/reference/latency_cdf.csv`.

### A3. SLO sensitivity

**Claim.** Once moderate batching slack is available, CocoServe consistently
converts a larger SLO budget into more deadline-feasible completions under
both stable and bursty arrivals.

**Command.**

```bash
python3 artifact.py eval --suite slo --runs 5
```

**Expected trend.** At a 250 ms SLO on the stable Poisson trace, reference
goodput is 40.83% for CocoServe, compared with 27.49% for Shepherd, 25.09% for
Clockwork, and 17.51% for Proteus. Results are in
`results/reference/slo_sweep.csv`.

### A4. Data-plane ablation

**Claim.** Non-work-conserving batching is the main data-plane gain; urgency
weighting provides an additional benefit that becomes more visible at tight
SLOs.

**Command.**

```bash
python3 artifact.py eval --suite dataplane --runs 5
```

**Expected trend.** At 250 ms, full CocoServe reaches 53.04% goodput,
CocoServe-NoUrgency reaches 50.64%, and CocoServe-NoNWC reaches 39.63%.
See `results/reference/dataplane_ablation.csv`.

### A5. Control-plane grouping and ILP variants

**Claim.** Affinity grouping has a workload- and SLO-dependent trade-off.
Automatic grouping balances interference and stranded capacity in the
intermediate regime. The current small-cluster experiment also shows that the
simpler HERD ILP can outperform Distance ILP, motivating the explicit ILP
ablation rather than assuming a universal winner.

**Commands.**

```bash
python3 artifact.py eval --suite controlplane --runs 5
python3 artifact.py eval --suite ilp --runs 5
```

**Expected trend.**

- Automatic grouping is strongest around the intermediate 150–200 ms SLO
  points, while G1 or GInf can win at the extremes.
- In the bundled ILP ablation, HERD ILP is stronger than both Distance ILP
  variants at the tested scale.

See `results/reference/controlplane_ablation.csv` and
`results/reference/ilp_ablation.csv`.

### A6. Scalability and scheduling overhead

**Claim.** CocoServe's two-stage design keeps online decisions lightweight and
continues scaling after centralized baselines plateau.

**Commands.**

```bash
python3 artifact.py eval --suite scalability --runs 5
python3 artifact.py eval --suite overhead --runs 5
```

The reference scalability curve reaches 95k req/s at 400 workers for
CocoServe, compared with 75k for Shepherd, 37.5k for Proteus, and 27.5k for
Clockwork. See `results/reference/scalability.csv`.

## Quick overrides for long experiments

These overrides validate each experiment path without attempting to reproduce
the paper's confidence intervals.

```bash
# One Poisson trace, one repetition.
mkdir -p /tmp/cocoserve-one-trace
cp inputs/generated_workloads/poisson/maf_peak30_2k.csv \
   /tmp/cocoserve-one-trace/
TRACE_ROOT=/tmp/cocoserve-one-trace RUN_NUM=1 SLEEP_START=0.25 \
  bash scripts/run_trace_benchmark_poisson.sh \
  2 mlu100 1 mlu270 1 1 250

# One SLO, one traffic pattern, two schedulers.
SLOS=250 SEND_METHODS=2 SCHED_IDS="1 4" N_RUNS=1 SLEEP_START=0.25 \
  bash scripts/run_slo_sweep.sh

# Small sensitivity check.
RUN_NUM=1 SWEEPS=planner RATE_LABELS=2k PLANNER_VALUES=200 \
  SLEEP_START=0.25 \
  bash scripts/run_cocoserve_sensitivity.sh

# Small planning-overhead matrix.
RUN_NUM=5 M_VALUES="2 4" W_VALUES="2 5" \
  bash scripts/run_cocoserve_planning_overhead.sh
```

## Plotting generated data

The experiment scripts print the exact output CSV path on completion. Common
plotting commands are:

```bash
python3 scripts/plot_trace_comparison.py \
  outputs/250/trace_poisson_<timestamp>.csv \
  outputs/250/trace_mmpp_<timestamp>.csv

python3 scripts/plot_slo_sweep.py \
  outputs/slo_sweep_executed_latency/slo_sweep_executed_latency_<timestamp>.csv

python3 scripts/plot_benefit_dataplane.py \
  outputs/benefit_dataplane/benefit_dataplane_<timestamp>.csv

python3 scripts/plot_scalability_slo_goodput.py \
  outputs/250/scalability/scalability_slo_goodput_summary_<timestamp>.csv
```

Use the concrete timestamp printed by the corresponding run.

## Variance and interpretation

- Workers simulate inference by sleeping for the latency in `config/*.csv`.
  No GPU clock or driver variance is involved, but host scheduling and timer
  granularity can still perturb results.
- Compare qualitative ranking and broad trends rather than requiring
  bit-for-bit equality with the reference CSVs.
- Run long experiments on an otherwise idle host. Five repetitions are the
  paper-reproduction setting; one repetition is only a smoke test.
- The latency CDF includes successful requests only. Always interpret it
  together with goodput to avoid survivor bias.

## Contact

For artifact-evaluation questions, use the paper's review channel during
anonymous review. After publication, use the public repository's issue
tracker or the maintainer address listed with the paper.
