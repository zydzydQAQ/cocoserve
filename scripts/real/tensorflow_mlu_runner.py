#!/usr/bin/env python3
"""Minimal TensorFlow graph runner for CocoServe real-MLU smoke tests.

The selected Cambricon TensorFlow image supplies TensorFlow, NumPy, the MLU
runtime, and a graph compiled/placed for its device generation. This script
does not download, convert, or silently place a graph on CPU.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import sys


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--device-type", required=True, choices=["mlu100", "mlu270"])
    parser.add_argument("--device-index", required=True, type=int)
    parser.add_argument("--model", required=True)
    parser.add_argument("--batch-size", required=True, type=int)
    parser.add_argument("--input-path", required=True)
    return parser.parse_args()


def load_manifest(path: Path, model: str) -> dict:
    with path.open(encoding="utf-8") as stream:
        manifest = json.load(stream)
    if model not in manifest:
        raise KeyError(f"model {model!r} is absent from {path}")
    return manifest[model]


def resolve_graph(manifest_path: Path, value: str) -> Path:
    graph = Path(value)
    if not graph.is_absolute():
        graph = manifest_path.parent / graph
    return graph.resolve()


def main() -> int:
    args = parse_args()
    if args.device_index < 0 or args.batch_size < 1:
        raise ValueError("device index must be non-negative and batch size positive")

    manifest_value = os.environ.get("COCOSERVE_MLU_MODEL_MANIFEST")
    if not manifest_value:
        raise RuntimeError("set COCOSERVE_MLU_MODEL_MANIFEST")
    manifest_path = Path(manifest_value).resolve()
    spec = load_manifest(manifest_path, args.model)

    # Set visibility before importing the vendor TensorFlow package.
    device_index = str(args.device_index)
    os.environ["MLU_VISIBLE_DEVICES"] = device_index
    os.environ["TF_MLU_VISIBLE_DEVICES"] = device_index

    import numpy as np  # noqa: PLC0415
    import tensorflow as tf  # noqa: PLC0415

    tf1 = tf.compat.v1
    tf1.disable_eager_execution()

    graph_path = resolve_graph(manifest_path, spec["graph"])
    graph_def = tf1.GraphDef()
    with graph_path.open("rb") as stream:
        graph_def.ParseFromString(stream.read())

    graph = tf.Graph()
    with graph.as_default():
        tf1.import_graph_def(graph_def, name="")

    mlu_ops = [
        op for op in graph.get_operations()
        if "MLU" in op.device.upper() or "MLU" in op.type.upper()
    ]
    if not mlu_ops:
        raise RuntimeError(
            f"{graph_path} has no explicit MLU placement/op; refusing CPU fallback"
        )

    input_tensor = graph.get_tensor_by_name(spec["input_tensor"])
    output_tensor = graph.get_tensor_by_name(spec["output_tensor"])
    shape = list(spec["input_shape"])
    if not shape:
        raise ValueError("input_shape must contain a batch dimension")
    shape[0] = args.batch_size
    if any(dimension is None for dimension in shape):
        raise ValueError("only the first input_shape dimension may be null")

    dtype = np.dtype(spec.get("dtype", "float32"))
    input_path = Path(args.input_path)
    if args.input_path != "/dev/null" and input_path.suffix == ".npy":
        data = np.load(input_path).astype(dtype, copy=False)
        if data.shape[0] == 1 and args.batch_size > 1:
            data = np.repeat(data, args.batch_size, axis=0)
        if list(data.shape) != shape:
            raise ValueError(f"input shape {list(data.shape)} does not match {shape}")
    else:
        data = np.zeros(shape, dtype=dtype)

    config = tf1.ConfigProto(allow_soft_placement=False)
    with tf1.Session(graph=graph, config=config) as session:
        session.run(output_tensor, feed_dict={input_tensor: data})

    print(
        f"[tensorflow-mlu-runner] device={args.device_type}:{args.device_index} "
        f"model={args.model} batch={args.batch_size} mlu_ops={len(mlu_ops)}"
    )
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:  # runner must convert all failures to nonzero exit
        print(f"[tensorflow-mlu-runner] ERROR: {error}", file=sys.stderr)
        raise SystemExit(2)
