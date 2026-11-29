#!/usr/bin/env python3
"""Convert the OpenCV Zoo NanoDet-Plus 416 ONNX network to RK3566 INT8."""

import argparse

from rknn.api import RKNN


def convert(source, dataset, destination):
    runtime = RKNN()
    try:
        if runtime.config(mean_values=[[103.53, 116.28, 123.675]],
                          std_values=[[57.375, 57.12, 58.395]],
                          quant_img_RGB2BGR=True, target_platform="rk3566") != 0:
            raise RuntimeError("RKNN configuration failed")
        if runtime.load_onnx(model=source) != 0:
            raise RuntimeError("RKNN model load failed")
        if runtime.build(do_quantization=True, dataset=dataset) != 0:
            raise RuntimeError("RKNN quantization failed")
        if runtime.export_rknn(destination) != 0:
            raise RuntimeError("RKNN export failed")
    finally:
        runtime.release()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", help="OpenCV Zoo NanoDet-Plus 416 ONNX export")
    parser.add_argument("dataset", help="RKNN quantization image list")
    parser.add_argument("destination", help="Output RKNN model")
    args = parser.parse_args()
    convert(args.source, args.dataset, args.destination)
