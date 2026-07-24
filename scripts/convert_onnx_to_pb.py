"""
Convert downloaded ONNX models to TF1 frozen graphs for pb_to_cambricon.

Pipeline per model:
    resources/<model>/<file>.onnx
        → onnx-tf → resources/<model>/saved_model/   (TF2 SavedModel)
        → freeze   → resources/<model>/frozen_graph.pb (TF1 frozen graph)
        → write    → resources/<model>/manifest.json   (node names for pb_to_cambricon)

Requirements:
    pip install onnx onnx-tf tensorflow

Usage:
    python scripts/convert_onnx_to_pb.py [--model MODEL_NAME] [--skip-existing]

The resulting frozen_graph.pb is a TF1-style GraphDef with all variables
converted to constants, ready for Cambricon's pb_to_cambricon tool.
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import shutil
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
BASE = os.path.abspath(os.path.join(SCRIPT_DIR, "..", "resources"))


def _check_imports() -> None:
    missing = []
    for pkg in ("onnx", "onnx_tf", "tensorflow"):
        try:
            __import__(pkg)
        except ImportError:
            missing.append(pkg)
    if missing:
        print(
            "ERROR: missing packages: "
            + ", ".join(missing)
            + "\nRun: pip install onnx onnx-tf tensorflow",
            file=sys.stderr,
        )
        sys.exit(1)


def _node_name(tensor_name: str) -> str:
    """Strip ':0' suffix to get the TF graph node name."""
    return tensor_name.split(":")[0]


def convert_model(model_dir: str, skip_existing: bool = False) -> bool:
    """
    Convert a single model directory.
    Returns True on success, False on failure.
    """
    import onnx  # noqa: PLC0415
    from onnx_tf.backend import prepare  # noqa: PLC0415
    import tensorflow as tf  # noqa: PLC0415
    from tensorflow.python.framework.convert_to_constants import (  # noqa: PLC0415
        convert_variables_to_constants_v2,
    )

    model_name = os.path.basename(model_dir)
    frozen_pb = os.path.join(model_dir, "frozen_graph.pb")
    manifest_path = os.path.join(model_dir, "manifest.json")

    if skip_existing and os.path.exists(frozen_pb) and os.path.exists(manifest_path):
        print(f"[SKIP] {model_name}: frozen_graph.pb already exists.")
        return True

    onnx_files = glob.glob(os.path.join(model_dir, "*.onnx"))
    if not onnx_files:
        print(f"[SKIP] {model_name}: no .onnx file found in {model_dir}.", file=sys.stderr)
        return False
    onnx_path = onnx_files[0]

    saved_model_dir = os.path.join(model_dir, "saved_model")

    print(f"\n[{model_name}] Loading ONNX: {os.path.basename(onnx_path)}")
    try:
        onnx_model = onnx.load(onnx_path)
        onnx.checker.check_model(onnx_model)
    except Exception as exc:
        print(f"[{model_name}] ONNX load/check failed: {exc}", file=sys.stderr)
        return False

    # -- ONNX → TF2 SavedModel ------------------------------------------------
    print(f"[{model_name}] Converting to TF SavedModel ...")
    if os.path.isdir(saved_model_dir):
        shutil.rmtree(saved_model_dir)
    try:
        tf_rep = prepare(onnx_model)
        tf_rep.export_graph(saved_model_dir)
    except Exception as exc:
        print(f"[{model_name}] onnx-tf conversion failed: {exc}", file=sys.stderr)
        return False

    # -- TF2 SavedModel → TF1 frozen graph ------------------------------------
    print(f"[{model_name}] Freezing to TF1 frozen_graph.pb ...")
    try:
        loaded = tf.saved_model.load(saved_model_dir)
        infer = loaded.signatures["serving_default"]

        frozen_func = convert_variables_to_constants_v2(infer)
        frozen_graph_def = frozen_func.graph.as_graph_def()

        tf.io.write_graph(
            frozen_graph_def,
            model_dir,
            "frozen_graph.pb",
            as_text=False,
        )

        # Collect node names, skipping resource/variable handles
        input_nodes = [
            _node_name(t.name)
            for t in frozen_func.inputs
            if t.dtype != tf.resource
        ]
        output_nodes = [_node_name(t.name) for t in frozen_func.outputs]

        # Deduplicate while preserving order
        seen: set[str] = set()
        input_nodes = [x for x in input_nodes if not (x in seen or seen.add(x))]  # type: ignore[func-returns-value]
        seen.clear()
        output_nodes = [x for x in output_nodes if not (x in seen or seen.add(x))]  # type: ignore[func-returns-value]

    except Exception as exc:
        print(f"[{model_name}] Freeze failed: {exc}", file=sys.stderr)
        return False

    # -- Write manifest -------------------------------------------------------
    manifest = {
        "model_name": model_name,
        "onnx_file": os.path.basename(onnx_path),
        "frozen_graph": "frozen_graph.pb",
        "input_nodes": input_nodes,
        "output_nodes": output_nodes,
    }
    with open(manifest_path, "w") as fh:
        json.dump(manifest, fh, indent=2)

    size_mb = os.path.getsize(frozen_pb) / 1024 / 1024
    print(
        f"[{model_name}] Done — frozen_graph.pb ({size_mb:.1f} MB)"
        f"\n  inputs : {input_nodes}"
        f"\n  outputs: {output_nodes}"
    )
    return True


def main() -> None:
    _check_imports()

    # Discover available models from resources/ directory
    available = sorted(
        d
        for d in os.listdir(BASE)
        if os.path.isdir(os.path.join(BASE, d)) and not d.startswith(".")
    )

    parser = argparse.ArgumentParser(
        description="Convert ONNX models to TF1 frozen graphs for pb_to_cambricon."
    )
    parser.add_argument(
        "--model",
        metavar="NAME",
        choices=available or None,
        help="Convert a single model (default: all). Choices: " + ", ".join(available),
    )
    parser.add_argument(
        "--skip-existing",
        action="store_true",
        default=False,
        help="Skip models whose frozen_graph.pb already exists.",
    )
    args = parser.parse_args()

    if args.model:
        targets = [os.path.join(BASE, args.model)]
    else:
        targets = [
            os.path.join(BASE, d)
            for d in available
            if glob.glob(os.path.join(BASE, d, "*.onnx"))
        ]

    if not targets:
        print("No models with .onnx files found under resources/. Run download_models.py first.")
        sys.exit(1)

    results: dict[str, bool] = {}
    for model_dir in targets:
        results[os.path.basename(model_dir)] = convert_model(
            model_dir, skip_existing=args.skip_existing
        )

    print("\n--- Summary ---")
    for name, ok in results.items():
        print(f"  {'OK' if ok else 'FAIL':4s}  {name}")

    if not all(results.values()):
        sys.exit(1)


if __name__ == "__main__":
    main()
