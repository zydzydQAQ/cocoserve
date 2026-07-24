"""
Download 12 classic CNN models as ONNX files from the onnxmodelzoo organisation
on HuggingFace into resources/<model_name>/.

All models use opset ≤ 12 so that onnx-tf can convert them to a TF frozen graph
for use with Cambricon's pb_to_cambricon tool.

Usage:
    pip install huggingface_hub
    python scripts/download_models.py [--model MODEL_NAME]

Next step — convert to TF1 frozen graph:
    pip install onnx onnx-tf tensorflow
    python scripts/convert_onnx_to_pb.py

Then compile for MLU270:
    bash scripts/convert_to_cambricon.sh
"""

import argparse
import glob
import os
import shutil
import sys

try:
    from huggingface_hub import hf_hub_download
except ImportError:
    print("ERROR: huggingface_hub is not installed. Run: pip install huggingface_hub")
    sys.exit(1)

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
BASE = os.path.join(SCRIPT_DIR, "..", "resources")

# (repo_id, filename_in_repo)
# All chosen at opset ≤ 12 for onnx-tf compatibility.
# High-opset originals replaced:
#   alexnet_Opset17          → bvlcalexnet-9  (opset 9)
#   inception_v3_Opset18     → inception-v3-9 (opset 9)
#   vgg16_Opset18_torch_hub  → vgg16-7        (opset 7)
#   vgg19_Opset18_torch_hub  → vgg19-7        (opset 7)
MODELS = {
    "alexnet":      ("onnxmodelzoo/bvlcalexnet-9",   "bvlcalexnet-9.onnx"),
    "inception_v1": ("onnxmodelzoo/inception-v1-9",  "inception-v1-9.onnx"),
    "inception_v3": ("onnxmodelzoo/inception-v3-9",  "inception-v3-9.onnx"),
    "mobileNet":    ("onnxmodelzoo/mobilenetv2-12",  "mobilenetv2-12.onnx"),
    "resnet18_v1":  ("onnxmodelzoo/resnet18-v1-7",   "resnet18-v1-7.onnx"),
    "resnet34_v1":  ("onnxmodelzoo/resnet34-v1-7",   "resnet34-v1-7.onnx"),
    "resnet50_v2":  ("onnxmodelzoo/resnet50-v2-7",   "resnet50-v2-7.onnx"),
    "resnet101_v2": ("onnxmodelzoo/resnet101-v2-7",  "resnet101-v2-7.onnx"),
    "resnet152_v2": ("onnxmodelzoo/resnet152-v2-7",  "resnet152-v2-7.onnx"),
    "squeezenet":   ("onnxmodelzoo/squeezenet1.0-9", "squeezenet1.0-9.onnx"),
    "vgg16":        ("onnxmodelzoo/vgg16-7",         "vgg16-7.onnx"),
    "vgg19":        ("onnxmodelzoo/vgg19-7",         "vgg19-7.onnx"),
}


def clean_stale_cache(dest_dir: str) -> None:
    """Remove HuggingFace partial download artefacts that block retries."""
    cache_root = os.path.join(dest_dir, ".cache", "huggingface", "download")
    if not os.path.isdir(cache_root):
        return
    removed = []
    for pattern in ("*.incomplete", "*.lock"):
        for path in glob.glob(os.path.join(cache_root, pattern)):
            try:
                os.remove(path)
                removed.append(os.path.basename(path))
            except OSError:
                pass
    if removed:
        print(f"  Cleaned stale cache: {', '.join(removed)}")


def download_all(only: str | None = None) -> None:
    targets = {k: v for k, v in MODELS.items() if only is None or k == only}
    total = len(targets)

    for i, (model_name, (repo_id, filename)) in enumerate(targets.items(), 1):
        dest_dir = os.path.abspath(os.path.join(BASE, model_name))
        dest_file = os.path.join(dest_dir, os.path.basename(filename))

        if os.path.exists(dest_file):
            print(f"[{i}/{total}] {model_name}: already exists, skipping.")
            continue

        os.makedirs(dest_dir, exist_ok=True)
        clean_stale_cache(dest_dir)
        print(f"[{i}/{total}] Downloading {model_name} from {repo_id} ...")

        try:
            cached = hf_hub_download(
                repo_id=repo_id,
                filename=filename,
                local_dir=dest_dir,
            )
            # hf_hub_download may place the file in a cache subdirectory when
            # filename contains path separators; move it to the flat dest_dir.
            if os.path.abspath(cached) != os.path.abspath(dest_file):
                shutil.move(cached, dest_file)
            print(f"[{i}/{total}] {model_name}: saved to {dest_file}")
        except Exception as e:
            print(f"[{i}/{total}] {model_name}: FAILED — {e}", file=sys.stderr)

    print("\nDone. Directory layout:")
    for model_name in MODELS:
        dest_dir = os.path.join(BASE, model_name)
        files = os.listdir(dest_dir) if os.path.isdir(dest_dir) else []
        onnx_files = [f for f in files if f.endswith(".onnx")]
        status = onnx_files[0] if onnx_files else "(missing)"
        print(f"  resources/{model_name}/{status}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Download ONNX models from HuggingFace.")
    parser.add_argument(
        "--model",
        metavar="NAME",
        choices=list(MODELS.keys()),
        help="Download a single model instead of all (choices: %(choices)s)",
    )
    args = parser.parse_args()
    download_all(only=args.model)
