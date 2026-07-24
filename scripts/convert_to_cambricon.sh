#!/usr/bin/env bash
# Convert all TF1 frozen graphs to Cambricon offline models using pb_to_cambricon.
#
# Prerequisites:
#   - Cambricon TensorFlow SDK installed and pb_to_cambricon on PATH
#     (typically sourced via: source /usr/local/neuware/bin/caffe_env.sh
#      or the equivalent env-setup script for your SDK version)
#   - python3 available for reading manifest.json files
#   - Each model's resources/<model>/frozen_graph.pb and manifest.json must exist
#     (run convert_onnx_to_pb.py first)
#
# Usage:
#   bash scripts/convert_to_cambricon.sh [--model MODEL_NAME] [--batch SIZES] \
#                                         [--core MLU270|MLU220] [--mode float32|float16]
#
# Examples:
#   bash scripts/convert_to_cambricon.sh
#   bash scripts/convert_to_cambricon.sh --model resnet50_v2 --batch "1,4,16"
#   bash scripts/convert_to_cambricon.sh --core MLU270 --mode float16
#
# Output:
#   resources/<model>/<model>_bs<B>.cambricon   for each batch size B

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BASE="$SCRIPT_DIR/../resources"

# ---- Defaults ---------------------------------------------------------------
FILTER_MODEL=""
BATCH_SIZES="1"
CORE_VERSION="MLU270"
DATA_MODE="float32"

# ---- Parse arguments --------------------------------------------------------
while [[ $# -gt 0 ]]; do
    case "$1" in
        --model)  FILTER_MODEL="$2";  shift 2 ;;
        --batch)  BATCH_SIZES="$2";   shift 2 ;;
        --core)   CORE_VERSION="$2";  shift 2 ;;
        --mode)   DATA_MODE="$2";     shift 2 ;;
        -h|--help)
            sed -n '/^# Usage:/,/^[^#]/p' "$0" | head -n -1 | sed 's/^# \?//'
            exit 0
            ;;
        *) echo "Unknown option: $1" >&2; exit 1 ;;
    esac
done

# ---- Sanity checks ----------------------------------------------------------
if ! command -v pb_to_cambricon &>/dev/null; then
    echo "ERROR: pb_to_cambricon not found on PATH." >&2
    echo "  Source the Cambricon TF SDK environment script first, e.g.:" >&2
    echo "    source /usr/local/neuware/bin/caffe_env.sh" >&2
    exit 1
fi

if ! command -v python3 &>/dev/null; then
    echo "ERROR: python3 required to parse manifest.json files." >&2
    exit 1
fi

# ---- Helper: read a field from manifest.json --------------------------------
read_manifest() {
    local manifest="$1" field="$2"
    python3 - <<EOF
import json, sys
d = json.load(open("$manifest"))
v = d.get("$field", [])
if isinstance(v, list):
    print(",".join(v))
else:
    print(v)
EOF
}

# ---- Collect model directories ----------------------------------------------
declare -a MODEL_DIRS
if [[ -n "$FILTER_MODEL" ]]; then
    if [[ ! -d "$BASE/$FILTER_MODEL" ]]; then
        echo "ERROR: No directory '$BASE/$FILTER_MODEL'" >&2
        exit 1
    fi
    MODEL_DIRS=("$BASE/$FILTER_MODEL")
else
    while IFS= read -r -d '' dir; do
        MODEL_DIRS+=("$dir")
    done < <(find "$BASE" -mindepth 1 -maxdepth 1 -type d ! -name '.*' -print0 | sort -z)
fi

# ---- Main loop --------------------------------------------------------------
SUCCESS=()
SKIP=()
FAIL=()

IFS=',' read -ra BATCH_LIST <<< "$BATCH_SIZES"

for model_dir in "${MODEL_DIRS[@]}"; do
    model_name="$(basename "$model_dir")"
    pb="$model_dir/frozen_graph.pb"
    manifest="$model_dir/manifest.json"

    if [[ ! -f "$pb" ]]; then
        echo "[SKIP] $model_name: frozen_graph.pb not found. Run convert_onnx_to_pb.py first."
        SKIP+=("$model_name")
        continue
    fi
    if [[ ! -f "$manifest" ]]; then
        echo "[SKIP] $model_name: manifest.json not found. Run convert_onnx_to_pb.py first."
        SKIP+=("$model_name")
        continue
    fi

    input_nodes="$(read_manifest "$manifest" input_nodes)"
    output_nodes="$(read_manifest "$manifest" output_nodes)"

    if [[ -z "$input_nodes" || -z "$output_nodes" ]]; then
        echo "[FAIL] $model_name: could not read input/output nodes from manifest.json" >&2
        FAIL+=("$model_name")
        continue
    fi

    echo ""
    echo "=== $model_name (core=$CORE_VERSION mode=$DATA_MODE) ==="
    echo "  input_nodes  : $input_nodes"
    echo "  output_nodes : $output_nodes"

    model_ok=true
    for bs in "${BATCH_LIST[@]}"; do
        out="$model_dir/${model_name}_bs${bs}.cambricon"
        echo "  [batch=$bs] → $out"

        if pb_to_cambricon \
                --pb_path       "$pb"            \
                --output        "$out"           \
                --input_nodes   "$input_nodes"   \
                --output_nodes  "$output_nodes"  \
                --batch_size    "$bs"            \
                --core_version  "$CORE_VERSION"  \
                --data_type     "$DATA_MODE"; then
            echo "  [batch=$bs] OK"
        else
            echo "  [batch=$bs] FAILED" >&2
            model_ok=false
        fi
    done

    if $model_ok; then
        SUCCESS+=("$model_name")
    else
        FAIL+=("$model_name")
    fi
done

# ---- Summary ----------------------------------------------------------------
echo ""
echo "============ Summary ============"
echo "Core   : $CORE_VERSION"
echo "Mode   : $DATA_MODE"
echo "Batches: $BATCH_SIZES"
echo ""
for n in "${SUCCESS[@]+"${SUCCESS[@]}"}"; do echo "  OK    $n"; done
for n in "${SKIP[@]+"${SKIP[@]}"}";    do echo "  SKIP  $n"; done
for n in "${FAIL[@]+"${FAIL[@]}"}";    do echo "  FAIL  $n"; done

[[ ${#FAIL[@]} -eq 0 ]]
