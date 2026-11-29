#!/usr/bin/env python3
"""Convert Rockchip's optimized YOLOv5n ONNX export into an RK3566 INT8 model."""

import argparse
from pathlib import Path
from tempfile import TemporaryDirectory

import onnx
from rknn.api import RKNN


def convert(source, dataset, destination):
    model = onnx.load(source)
    graph = model.graph
    input_shape = graph.input[0].type.tensor_type.shape
    if (
        len(graph.input) != 1
        or [d.dim_value for d in input_shape.dim] != [1, 3, 640, 640]
        or [[d.dim_value for d in output.type.tensor_type.shape.dim]
            for output in graph.output] != [[1, 255, size, size] for size in (80, 40, 20)]
    ):
        raise ValueError("Expected the optimized 640×640 Rockchip YOLOv5n ONNX export")

    # The exported heads are fully convolutional. Rerun shape inference
    # after lowering the input and output spatial dimensions.
    for value in graph.value_info:
        value.type.tensor_type.ClearField("shape")
    input_shape.dim[2].dim_value = 320
    input_shape.dim[3].dim_value = 320
    for output, size in zip(graph.output, (40, 20, 10)):
        output.type.tensor_type.shape.dim[2].dim_value = size
        output.type.tensor_type.shape.dim[3].dim_value = size
    model = onnx.shape_inference.infer_shapes(model, strict_mode=True)
    onnx.checker.check_model(model)

    with TemporaryDirectory() as directory:
        resized = Path(directory) / "yolov5n-320.onnx"
        onnx.save(model, resized)
        runtime = RKNN(verbose=False)
        try:
            if runtime.config(mean_values=[[0, 0, 0]], std_values=[[255, 255, 255]],
                              target_platform="rk3566") != 0:
                raise RuntimeError("RKNN configuration failed")
            if runtime.load_onnx(model=str(resized)) != 0:
                raise RuntimeError("RKNN model load failed")
            if runtime.build(do_quantization=True, dataset=str(dataset)) != 0:
                raise RuntimeError("RKNN quantization failed")
            if runtime.export_rknn(str(destination)) != 0:
                raise RuntimeError("RKNN export failed")
        finally:
            runtime.release()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="Rockchip YOLOv5n ONNX export")
    parser.add_argument("dataset", type=Path, help="RKNN quantization image list")
    parser.add_argument("destination", type=Path, help="Output RKNN model")
    args = parser.parse_args()
    convert(args.source, args.dataset.resolve(), args.destination.resolve())
