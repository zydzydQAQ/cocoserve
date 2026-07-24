"""
[Alternative] Freeze TF-Slim checkpoints to TF1 frozen graphs for pb_to_cambricon.

Run after download_tfslim_models.py.  For the 4 models missing from TF-Slim
(alexnet, resnet18_v1, resnet34_v1, squeezenet), run download_models.py +
convert_onnx_to_pb.py instead.

Requirements:
    pip install tf-slim tensorflow

Usage:
    python scripts/freeze_tfslim_models.py [--model MODEL_NAME] [--num-classes 1000]

Output per model:
    resources/<model>/frozen_graph.pb   — TF1 frozen graph
    resources/<model>/manifest.json     — input/output node names for pb_to_cambricon

Node names written to manifest.json are the standard TF-Slim inference-graph
names, verified against each model's slim.nets definition.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from typing import Callable

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
BASE = os.path.abspath(os.path.join(SCRIPT_DIR, "..", "resources"))

# Each entry: (ckpt_stem, input_node, output_node, build_fn_name, image_size)
# build_fn_name is the key into BUILDERS below.
SLIM_MODELS: dict[str, tuple[str, str, str, str, int]] = {
    "inception_v1": (
        "inception_v1.ckpt",
        "input",
        "InceptionV1/Logits/SpatialSqueeze",
        "inception_v1",
        224,
    ),
    "inception_v3": (
        "inception_v3.ckpt",
        "input",
        "InceptionV3/Predictions/Reshape_1",
        "inception_v3",
        299,
    ),
    "mobileNet": (
        "mobilenet_v1_1.0_224.ckpt",
        "input",
        "MobilenetV1/Predictions/Reshape_1",
        "mobilenet_v1",
        224,
    ),
    "resnet50_v2": (
        "resnet_v2_50.ckpt",
        "input",
        "resnet_v2_50/predictions/Reshape_1",
        "resnet_v2_50",
        224,
    ),
    "resnet101_v2": (
        "resnet_v2_101.ckpt",
        "input",
        "resnet_v2_101/predictions/Reshape_1",
        "resnet_v2_101",
        224,
    ),
    "resnet152_v2": (
        "resnet_v2_152.ckpt",
        "input",
        "resnet_v2_152/predictions/Reshape_1",
        "resnet_v2_152",
        224,
    ),
    "vgg16": (
        "vgg_16.ckpt",
        "input",
        "vgg_16/fc8/squeezed",
        "vgg_16",
        224,
    ),
    "vgg19": (
        "vgg_19.ckpt",
        "input",
        "vgg_19/fc8/squeezed",
        "vgg_19",
        224,
    ),
}


def _check_imports() -> None:
    missing = []
    for pkg in ("tensorflow", "tf_slim"):
        try:
            __import__(pkg)
        except ImportError:
            missing.append(pkg)
    if missing:
        print(
            "ERROR: missing packages: "
            + ", ".join(missing)
            + "\nRun: pip install tensorflow tf-slim",
            file=sys.stderr,
        )
        sys.exit(1)


def _build_graph(
    model_key: str,
    num_classes: int,
    image_size: int,
) -> tuple[object, object]:
    """
    Build the inference graph using tf-slim and return (inputs_tensor, logits_tensor).
    """
    import tensorflow.compat.v1 as tf  # noqa: PLC0415
    import tf_slim as slim  # noqa: PLC0415
    from tf_slim.nets import inception, mobilenet_v1, resnet_v2, vgg  # noqa: PLC0415

    inputs = tf.placeholder(
        tf.float32,
        shape=[None, image_size, image_size, 3],
        name="input",
    )

    builders: dict[str, Callable] = {
        "inception_v1": lambda x: inception.inception_v1(
            x, num_classes=num_classes, is_training=False
        ),
        "inception_v3": lambda x: inception.inception_v3(
            x, num_classes=num_classes, is_training=False
        ),
        "mobilenet_v1": lambda x: mobilenet_v1.mobilenet_v1(
            x, num_classes=num_classes, is_training=False
        ),
        "resnet_v2_50": lambda x: resnet_v2.resnet_v2_50(
            x, num_classes=num_classes, is_training=False
        ),
        "resnet_v2_101": lambda x: resnet_v2.resnet_v2_101(
            x, num_classes=num_classes, is_training=False
        ),
        "resnet_v2_152": lambda x: resnet_v2.resnet_v2_152(
            x, num_classes=num_classes, is_training=False
        ),
        "vgg_16": lambda x: vgg.vgg_16(x, num_classes=num_classes, is_training=False),
        "vgg_19": lambda x: vgg.vgg_19(x, num_classes=num_classes, is_training=False),
    }

    logits, _ = builders[model_key](inputs)
    return inputs, logits


def freeze_model(
    model_name: str,
    num_classes: int = 1000,
    skip_existing: bool = False,
) -> bool:
    import tensorflow.compat.v1 as tf  # noqa: PLC0415

    tf.disable_v2_behavior()

    ckpt_stem, input_node, output_node, builder_key, image_size = SLIM_MODELS[model_name]
    model_dir = os.path.join(BASE, model_name)
    frozen_pb = os.path.join(model_dir, "frozen_graph.pb")
    manifest_path = os.path.join(model_dir, "manifest.json")

    if skip_existing and os.path.exists(frozen_pb):
        print(f"[SKIP] {model_name}: frozen_graph.pb already exists.")
        return True

    # Locate checkpoint
    ckpt_stem_no_ext = os.path.splitext(ckpt_stem)[0]
    ckpt_path = os.path.join(model_dir, ckpt_stem_no_ext)
    if not os.path.exists(ckpt_path + ".index"):
        # TF-Slim checkpoints sometimes omit the extension in the file listing
        candidates = [
            f for f in os.listdir(model_dir)
            if f.startswith(ckpt_stem_no_ext) and f.endswith(".index")
        ] if os.path.isdir(model_dir) else []
        if candidates:
            ckpt_path = os.path.join(model_dir, candidates[0][:-6])  # strip .index
        else:
            print(
                f"[FAIL] {model_name}: checkpoint not found at {ckpt_path}.*  "
                "Run download_tfslim_models.py first.",
                file=sys.stderr,
            )
            return False

    print(f"\n[{model_name}] Building graph (image_size={image_size}, classes={num_classes}) ...")
    tf.reset_default_graph()

    try:
        inputs, logits = _build_graph(builder_key, num_classes, image_size)
    except Exception as exc:
        print(f"[{model_name}] Graph build failed: {exc}", file=sys.stderr)
        return False

    print(f"[{model_name}] Restoring checkpoint: {ckpt_path} ...")
    try:
        with tf.Session() as sess:
            saver = tf.train.Saver()
            saver.restore(sess, ckpt_path)

            frozen_graph_def = tf.graph_util.convert_variables_to_constants(
                sess,
                sess.graph.as_graph_def(),
                [output_node],
            )
    except Exception as exc:
        print(f"[{model_name}] Freeze failed: {exc}", file=sys.stderr)
        return False

    tf.io.write_graph(frozen_graph_def, model_dir, "frozen_graph.pb", as_text=False)

    size_mb = os.path.getsize(frozen_pb) / 1024 / 1024
    manifest = {
        "model_name": model_name,
        "source": "tf-slim",
        "checkpoint": os.path.basename(ckpt_path),
        "frozen_graph": "frozen_graph.pb",
        "input_nodes": [input_node],
        "output_nodes": [output_node],
        "image_size": image_size,
        "num_classes": num_classes,
    }
    with open(manifest_path, "w") as fh:
        json.dump(manifest, fh, indent=2)

    print(
        f"[{model_name}] Done — frozen_graph.pb ({size_mb:.1f} MB)"
        f"\n  input : {input_node}"
        f"\n  output: {output_node}"
    )
    return True


def main() -> None:
    _check_imports()

    parser = argparse.ArgumentParser(
        description="Freeze TF-Slim checkpoints to TF1 frozen graphs for pb_to_cambricon."
    )
    parser.add_argument(
        "--model",
        metavar="NAME",
        choices=list(SLIM_MODELS.keys()),
        help="Freeze a single model (default: all). Choices: %(choices)s",
    )
    parser.add_argument(
        "--num-classes",
        type=int,
        default=1000,
        help="Number of output classes (default: 1000 for ImageNet).",
    )
    parser.add_argument(
        "--skip-existing",
        action="store_true",
        default=False,
        help="Skip models whose frozen_graph.pb already exists.",
    )
    args = parser.parse_args()

    targets = [args.model] if args.model else list(SLIM_MODELS.keys())
    results: dict[str, bool] = {}
    for name in targets:
        results[name] = freeze_model(name, args.num_classes, args.skip_existing)

    print("\n--- Summary ---")
    for name, ok in results.items():
        print(f"  {'OK' if ok else 'FAIL':4s}  {name}")

    if not all(results.values()):
        sys.exit(1)


if __name__ == "__main__":
    main()
