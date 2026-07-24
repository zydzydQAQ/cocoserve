# Two-node MLU deployment

This deployment targets the following fixed cluster:

| Host | Role | Devices |
|---|---|---|
| `172.31.225.157` | Server, client, workers | 3 × MLU100 |
| `172.31.225.193` | Workers | 2 × MLU270 |

The server listens on TCP port `19901` on all IPv4 interfaces. Keeping the
server and client on `172.31.225.157` makes end-to-end deadline timestamps use
one host clock. Worker completion timestamps are normalized by the server, so
clock skew on `172.31.225.193` does not alter the SLO result.

## Observed connectivity

On 2026-07-24, both hosts replied to four ICMP echo requests with zero loss
and sub-millisecond latency. TCP port 22 accepted a connection on both hosts,
but neither SSH service completed its banner exchange within five seconds.
Consequently, the remote operating system, driver, card inventory, and
TensorFlow environment have not yet been verified.

## Execution modes

### Fast simulator

This mode uses the production 3+2 topology but sleeps for the latency stored in
`config/profiler.csv`. It does not use MLU hardware:

```bash
bash scripts/run_simulator_quick.sh
```

Override `TASK_NUM`, `SLO_MS`, or `SCHED_IDS` as environment variables. The
default runs only CocoServe (`SCHED_IDS=4`) with 200 requests.

### Real MLU backend

The real backend delegates each scheduled batch to an executable supplied by
the selected MLU TensorFlow image. Set `COCOSERVE_MLU_RUNNER` to that
executable. CocoServe invokes it without a shell:

```text
RUNNER \
  --device-type mlu100|mlu270 \
  --device-index N \
  --model MODEL_NAME \
  --batch-size N \
  --input-path PATH
```

Exit status zero means inference completed. Any other status is reported as an
execution failure. CocoServe measures actual wall time around the runner and
uses that value for utilization.

The runner is deliberately external because MLU100 and MLU270 TensorFlow
images can expose incompatible SDK and graph-loading APIs. A runner must load
the model artifacts expected by the paper and bind the requested device
index. Sleeping or immediately returning success is not a real-hardware run.

For a quick TensorFlow graph smoke test, the repository includes
`scripts/real/tensorflow_mlu_runner.py` and
`config/mlu_models.example.json`. Copy the example manifest, provide the real
graph/tensor names for every evaluated model, and set:

```bash
export COCOSERVE_MLU_RUNNER="$PWD/scripts/real/tensorflow_mlu_runner.py"
export COCOSERVE_MLU_MODEL_MANIFEST=/absolute/path/to/mlu_models.json
```

The supplied runner refuses a graph with no explicit MLU operation or device
placement and disables TensorFlow soft placement, preventing a CPU execution
from being reported as an MLU result. It loads a graph for every batch and is
therefore a correctness smoke runner, not a paper-performance runner. For
performance evaluation, point `COCOSERVE_MLU_RUNNER` at a persistent,
model-caching MLU service client implementing the same command-line contract.

## Minimal node contract

Both nodes need the CocoServe source or built binaries plus:

- x86-64 Linux, Bash, and the runtime libraries required by the built binary;
- TCP access from `172.31.225.193` to `172.31.225.157:19901`;
- matching `config/profiler.csv`;
- the site MLU driver and `/dev/cambricon_dev*` device nodes;
- the appropriate MLU TensorFlow runtime and model files; and
- an executable runner implementing the contract above.

For source builds, the additional requirements are CMake 3.16+, a C++14
compiler, Python 3, Protobuf compiler/development library, standalone Asio,
zlib, and the bundled x86-64 HiGHS/OpenBLAS libraries.

Run the non-mutating node check before starting:

```bash
COCOSERVE_MLU_RUNNER=/absolute/path/to/runner \
  bash scripts/real/preflight_node.sh mlu100 3

COCOSERVE_MLU_RUNNER=/absolute/path/to/runner \
  bash scripts/real/preflight_node.sh mlu270 2
```

## Startup order

Copy the same CocoServe revision and profiler to both machines and build it
inside each machine's existing MLU TensorFlow image or directly from source.

On `172.31.225.157`, terminal 1:

```bash
bash scripts/real/run_server.sh
```

On `172.31.225.157`, terminal 2:

```bash
export COCOSERVE_MLU_RUNNER=/absolute/path/to/mlu100-runner
export COCOSERVE_WORKER_NAME=172.31.225.157
bash scripts/real/run_worker_node.sh mlu100 3
```

On `172.31.225.193`:

```bash
export COCOSERVE_MLU_RUNNER=/absolute/path/to/mlu270-runner
export COCOSERVE_WORKER_NAME=172.31.225.193
bash scripts/real/run_worker_node.sh mlu270 2
```

Wait until the server log contains five `Worker registered` lines. Then run
the client on `172.31.225.157`:

```bash
IMAGE_PATH=/absolute/path/to/input \
  bash scripts/real/run_client.sh
```

Use each site's existing MLU TensorFlow image as `BASE_IMAGE` when building a
container. Run the containers with host networking and the site's standard
Cambricon device exposure; device flags vary by driver release and therefore
are not hard-coded in this repository.
