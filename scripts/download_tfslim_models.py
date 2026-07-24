"""
[Alternative] Download TF-Slim pre-trained checkpoints from the official
TensorFlow model zoo (download.tensorflow.org) into resources/<model_name>/.

Use this as an alternative to download_models.py + convert_onnx_to_pb.py when
onnx-tf conversion fails (e.g. unsupported ops, opset incompatibilities).
TF-Slim checkpoints are native TF1 format and freeze cleanly to .pb.

Coverage (8 of 12 models — see note below):
    inception_v1, inception_v3, mobileNet, resnet50_v2, resnet101_v2,
    resnet152_v2, vgg16, vgg19

NOT available in TF-Slim zoo (use ONNX for these 4):
    alexnet, resnet18_v1, resnet34_v1, squeezenet

Usage:
    pip install requests tqdm
    python scripts/download_tfslim_models.py [--model MODEL_NAME]

Next step — freeze checkpoints to frozen_graph.pb:
    pip install tf-slim tensorflow
    python scripts/freeze_tfslim_models.py
"""

from __future__ import annotations

import argparse
import os
import sys
import tarfile

try:
    import requests
    from tqdm import tqdm
except ImportError:
    print(
        "ERROR: missing packages. Run: pip install requests tqdm",
        file=sys.stderr,
    )
    sys.exit(1)

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
BASE = os.path.abspath(os.path.join(SCRIPT_DIR, "..", "resources"))

TF_MODELS_BASE = "http://download.tensorflow.org/models"

# (archive_url, checkpoint_stem_inside_archive)
# The archive stem is used to locate the .ckpt meta/index/data files after extraction.
SLIM_MODELS: dict[str, tuple[str, str]] = {
    "inception_v1": (
        f"{TF_MODELS_BASE}/inception_v1_2016_08_28.tar.gz",
        "inception_v1.ckpt",
    ),
    "inception_v3": (
        f"{TF_MODELS_BASE}/inception_v3_2016_08_28.tar.gz",
        "inception_v3.ckpt",
    ),
    "mobileNet": (
        f"{TF_MODELS_BASE}/mobilenet_v1_2018_02_22/mobilenet_v1_1.0_224.tgz",
        "mobilenet_v1_1.0_224.ckpt",
    ),
    "resnet50_v2": (
        f"{TF_MODELS_BASE}/resnet_v2_50_2017_04_14.tar.gz",
        "resnet_v2_50.ckpt",
    ),
    "resnet101_v2": (
        f"{TF_MODELS_BASE}/resnet_v2_101_2017_04_14.tar.gz",
        "resnet_v2_101.ckpt",
    ),
    "resnet152_v2": (
        f"{TF_MODELS_BASE}/resnet_v2_152_2017_04_14.tar.gz",
        "resnet_v2_152.ckpt",
    ),
    "vgg16": (
        f"{TF_MODELS_BASE}/vgg_16_2016_08_28.tar.gz",
        "vgg_16.ckpt",
    ),
    "vgg19": (
        f"{TF_MODELS_BASE}/vgg_19_2016_08_28.tar.gz",
        "vgg_19.ckpt",
    ),
}


def _download_file(url: str, dest_path: str) -> None:
    """Stream-download url to dest_path with a progress bar."""
    resp = requests.get(url, stream=True, timeout=120)
    resp.raise_for_status()
    total = int(resp.headers.get("content-length", 0))
    with (
        open(dest_path, "wb") as fh,
        tqdm(total=total, unit="B", unit_scale=True, desc=os.path.basename(dest_path)) as bar,
    ):
        for chunk in resp.iter_content(chunk_size=1 << 20):
            fh.write(chunk)
            bar.update(len(chunk))


def download_all(only: str | None = None) -> None:
    targets = {k: v for k, v in SLIM_MODELS.items() if only is None or k == only}
    total = len(targets)

    for i, (model_name, (url, ckpt_stem)) in enumerate(targets.items(), 1):
        dest_dir = os.path.join(BASE, model_name)
        ckpt_file = os.path.join(dest_dir, ckpt_stem)

        # Check whether any file with this stem already exists
        stem_no_ext = os.path.splitext(ckpt_stem)[0]
        existing = [
            f for f in os.listdir(dest_dir)
            if os.path.isfile(os.path.join(dest_dir, f))
            and f.startswith(stem_no_ext)
            and not f.endswith(".onnx")
        ] if os.path.isdir(dest_dir) else []

        if existing:
            print(f"[{i}/{total}] {model_name}: checkpoint already exists ({existing[0]}), skipping.")
            continue

        os.makedirs(dest_dir, exist_ok=True)
        archive_name = os.path.basename(url)
        archive_path = os.path.join(dest_dir, archive_name)

        print(f"[{i}/{total}] Downloading {model_name} ...")
        try:
            _download_file(url, archive_path)
        except Exception as exc:
            print(f"[{i}/{total}] {model_name}: download FAILED — {exc}", file=sys.stderr)
            continue

        print(f"[{i}/{total}] {model_name}: extracting {archive_name} ...")
        try:
            with tarfile.open(archive_path, "r:gz") as tf_arc:
                tf_arc.extractall(dest_dir)
        except Exception as exc:
            print(f"[{i}/{total}] {model_name}: extraction FAILED — {exc}", file=sys.stderr)
            continue

        os.remove(archive_path)
        print(f"[{i}/{total}] {model_name}: done → {dest_dir}")

    print("\nDone. Directory layout:")
    for model_name in SLIM_MODELS:
        dest_dir = os.path.join(BASE, model_name)
        ckpt_stem = os.path.splitext(SLIM_MODELS[model_name][1])[0]
        files = os.listdir(dest_dir) if os.path.isdir(dest_dir) else []
        ckpt_files = [f for f in files if f.startswith(ckpt_stem)]
        status = ckpt_files[0] if ckpt_files else "(missing)"
        print(f"  resources/{model_name}/{status}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(
        description="Download TF-Slim checkpoints for 8 classic CNN models."
    )
    parser.add_argument(
        "--model",
        metavar="NAME",
        choices=list(SLIM_MODELS.keys()),
        help="Download a single model (default: all). Choices: %(choices)s",
    )
    args = parser.parse_args()
    download_all(only=args.model)
