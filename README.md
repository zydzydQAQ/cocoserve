# Artifact Evaluation for CocoServe [FAST'26]

This repository contains the source code, scripts, configurations, and
reference results required to reproduce and evaluate the CocoServe artifact.

CocoServe is a two-stage scheduler for heterogeneous inference clusters. The
artifact provides:

- a fast simulator that needs no accelerator;
- a two-node deployment for 3 × MLU100 and 2 × MLU270;
- Clockwork, Proteus, and Shepherd baselines; and
- scripts for the paper's main evaluation, ablations, and plots.

---

## Overview

Reviewers can use this artifact to:

- build and test CocoServe from source;
- run a one-minute functional check;
- simulate the target `3 × MLU100 + 2 × MLU270` cluster;
- connect real MLU TensorFlow runners on two machines; and
- reproduce the Poisson, MMPP, SLO, ablation, and scalability results.

The default worker is a simulator: it sleeps for the latency recorded in
`config/profiler.csv`. Real MLU execution must use the explicit `external`
backend described below.

## Project Structure

```text
.
├── config/                 # Profiles, cluster configuration, model manifest
├── docs/                   # AE notes and two-node MLU instructions
├── examples/               # Server, worker, and client entry points
├── include/cocoserve/      # Public C++ headers
├── inputs/                 # Poisson and MMPP workloads
├── results/reference/      # Reference CSV files and figures
├── scripts/                # Simulator, real-machine, evaluation, and plot scripts
├── src/                    # CocoServe and baseline implementations
├── tests/                  # Unit and end-to-end tests
├── third_party/            # GoogleTest and HiGHS/OpenBLAS
├── artifact.py             # Main build/test/evaluation command
├── Dockerfile              # Adds CocoServe to an existing local image
└── CMakeLists.txt
```

Generated files are written to `build/`, `outputs/`, and `results/quick/`.

## Prerequisites

### System Requirements

- x86-64 Linux
- 4 or more CPU cores
- 4 GB or more memory
- 2 GB free disk space
- MLU hardware is **not** required for the simulator

### Required System Packages

For Debian or Ubuntu, install the complete minimal build environment:

```bash
sudo apt-get update
sudo apt-get install -y \
    build-essential cmake ninja-build \
    libasio-dev libprotobuf-dev protobuf-compiler \
    zlib1g-dev \
    python3 \
    gawk procps psmisc
```

These packages provide:

- `g++` and `make`: C++ compilation;
- `cmake` and `ninja`: build configuration and parallel builds;
- `libasio-dev`: TCP networking headers;
- `protobuf-compiler` and `libprotobuf-dev`: protocol code generation/runtime;
- `zlib1g-dev`: HiGHS/OpenBLAS link dependency;
- `python3`: the `artifact.py` entry point; and
- `gawk`, `procps`, and `psmisc`: experiment parsing and process cleanup.

No Python package is required to build, test, or run experiments.

Plotting is optional. Install plotting packages only when regenerating figures:

```bash
sudo apt-get install -y python3-pip
python3 -m pip install -r requirements.txt
```

### Check the Environment

Run these commands before building:

```bash
cmake --version
g++ --version
python3 --version
protoc --version
test -f /usr/include/asio.hpp
```

Each command must succeed. The build also checks that Protobuf and zlib can be
linked.

## Getting Started

Run every command from the CocoServe repository root.

### Step 1: Build CocoServe

```bash
python3 artifact.py build
```

This creates the `build/` directory and compiles the server, worker, client,
benchmarks, and tests.

Expected final build targets include:

```text
server_main
worker_main
client_main
test_e2e
test_external_runner
```

### Step 2: Run Correctness Tests

```bash
python3 artifact.py test --skip-build
```

Expected result:

```text
100% tests passed, 0 tests failed out of 10
```

The tests cover the profiler, task queues, worker registry, schedulers,
client metrics, networking, and the external-runner process contract.

### Step 3: Run the Quick Artifact Check

```bash
python3 artifact.py quick --skip-build
```

This command runs all tests and compares Clockwork, Proteus, Shepherd, and
CocoServe with a small workload.

Expected completion message:

```text
[artifact] Quick evaluation passed.
```

The result is written to:

```text
results/quick/comparison.csv
```

Expected runtime is approximately one minute.

## Running the Fast Simulator

Run the exact target topology locally:

```bash
bash scripts/run_simulator_quick.sh
```

The default configuration is:

```text
Workers:   3 × MLU100 + 2 × MLU270
Scheduler: CocoServe
Requests:  200
SLO:       250 ms
Backend:   profiler-driven simulator
```

The summary is written to:

```text
results/quick/two_node_simulator.csv
```

To change the workload:

```bash
TASK_NUM=1000 SLO_MS=250 bash scripts/run_simulator_quick.sh
```

To compare all four schedulers:

```bash
SCHED_IDS="1 2 3 4" bash scripts/run_simulator_quick.sh
```

## Running on the Two Real MLU Machines

The target cluster is:

| Host | Processes | Devices |
|---|---|---|
| `172.31.225.157` | Server, client, workers | 3 × MLU100 |
| `172.31.225.193` | Workers | 2 × MLU270 |

Both hosts must contain the same CocoServe revision, `config/profiler.csv`,
MLU model files, and a runner compatible with their TensorFlow image.

### Step 1: Build on Both Hosts

Run on both `172.31.225.157` and `172.31.225.193`:

```bash
python3 artifact.py build
python3 artifact.py test --skip-build
```

If using an existing local MLU TensorFlow image, build without downloading
another Linux image:

```bash
docker image inspect YOUR_LOCAL_MLU_TENSORFLOW_IMAGE
docker build --pull=false --network=none \
    --build-arg BASE_IMAGE=YOUR_LOCAL_MLU_TENSORFLOW_IMAGE \
    -t cocoserve-mlu .
```

### Step 2: Prepare the Model Manifest

On each host:

```bash
cp config/mlu_models.example.json config/mlu_models.json
```

Edit `config/mlu_models.json` and set the real graph path, input tensor,
output tensor, shape, and data type for every model used by the workload.

Then set:

```bash
export COCOSERVE_MLU_RUNNER="$PWD/scripts/real/tensorflow_mlu_runner.py"
export COCOSERVE_MLU_MODEL_MANIFEST="$PWD/config/mlu_models.json"
```

The supplied runner rejects CPU fallback. It succeeds only when the graph has
an explicit MLU operation or MLU device placement.

### Step 3: Check the MLU100 Node

Run on `172.31.225.157`:

```bash
ls -l /dev/cambricon_dev*
cnmon info
COCOSERVE_MLU_RUNNER="$PWD/scripts/real/tensorflow_mlu_runner.py" \
COCOSERVE_MLU_MODEL_MANIFEST="$PWD/config/mlu_models.json" \
    bash scripts/real/preflight_node.sh mlu100 3
```

The preflight must report:

```text
[preflight] PASS ... device=mlu100x3 backend=external
```

### Step 4: Check the MLU270 Node

Run on `172.31.225.193`:

```bash
ls -l /dev/cambricon_dev*
cnmon info
COCOSERVE_MLU_RUNNER="$PWD/scripts/real/tensorflow_mlu_runner.py" \
COCOSERVE_MLU_MODEL_MANIFEST="$PWD/config/mlu_models.json" \
    bash scripts/real/preflight_node.sh mlu270 2
```

The preflight must report:

```text
[preflight] PASS ... device=mlu270x2 backend=external
```

### Step 5: Start the Server

Run on `172.31.225.157`:

```bash
bash scripts/real/run_server.sh
```

Expected message:

```text
[Server] Listening on port 19901 scheduler=CocoServe
```

Keep this terminal running.

### Step 6: Start the Three MLU100 Workers

Open another terminal on `172.31.225.157`:

```bash
export COCOSERVE_MLU_RUNNER="$PWD/scripts/real/tensorflow_mlu_runner.py"
export COCOSERVE_MLU_MODEL_MANIFEST="$PWD/config/mlu_models.json"
export COCOSERVE_WORKER_NAME=172.31.225.157
bash scripts/real/run_worker_node.sh mlu100 3
```

### Step 7: Start the Two MLU270 Workers

Run on `172.31.225.193`:

```bash
export COCOSERVE_MLU_RUNNER="$PWD/scripts/real/tensorflow_mlu_runner.py"
export COCOSERVE_MLU_MODEL_MANIFEST="$PWD/config/mlu_models.json"
export COCOSERVE_WORKER_NAME=172.31.225.193
bash scripts/real/run_worker_node.sh mlu270 2
```

Wait until the server has printed five `Worker registered` lines.

### Step 8: Run a Small Real-MLU Workload

Run on `172.31.225.157`:

```bash
IMAGE_PATH=/absolute/path/to/input.npy \
TASK_NUM=20 \
SLO_MS=1000 \
bash scripts/real/run_client.sh
```

Confirm that:

- the TensorFlow runner prints `mlu_ops=` with a positive value;
- results contain worker names from both machines;
- `Missing count` is zero; and
- no runner reports CPU fallback.

The Python runner loads a graph for every batch and is intended for a
correctness smoke test. Use a persistent, model-caching runner for performance
measurements.

Detailed troubleshooting and the runner command contract are in
[`docs/two-node-mlu.md`](docs/two-node-mlu.md).

## Running the Evaluation

Run the main Poisson and MMPP comparison:

```bash
python3 artifact.py eval --suite core --runs 5 --skip-build
```

Raw results are written under `outputs/250/`. Expected runtime is approximately
3–4 hours on an otherwise idle 8-core host.

Run individual studies:

```bash
python3 artifact.py eval --suite slo --runs 5 --skip-build
python3 artifact.py eval --suite dataplane --runs 5 --skip-build
python3 artifact.py eval --suite controlplane --runs 5 --skip-build
python3 artifact.py eval --suite ilp --runs 5 --skip-build
python3 artifact.py eval --suite scalability --runs 5 --skip-build
python3 artifact.py eval --suite overhead --runs 5 --skip-build
python3 artifact.py eval --suite sensitivity --runs 5 --skip-build
```

Regenerate the bundled reference figure after installing `requirements.txt`:

```bash
python3 artifact.py plot-reference
```

The figure is written to `results/reference/figures/`.

## Notes for Artifact Evaluation

See [`docs/ae-notes.md`](docs/ae-notes.md) for:

- the claim-to-command matrix;
- expected quantitative results and qualitative trends;
- one-run overrides for long experiments;
- output file schemas; and
- known sources of experimental variance.

## License

CocoServe is released under the [MIT License](LICENSE). Dependency licenses
and architecture notes are documented in
[`THIRD_PARTY.md`](THIRD_PARTY.md).
