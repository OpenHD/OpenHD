# Zero 3W object detection

The primary native Rockchip camera sends a downsampled NV12 frame to a separate
RKNN process up to five times per second. The default copy uses a 320-pixel
long edge, and the detector letterboxes the sample to the model input. Camera
capture makes a nonblocking Unix datagram send and immediately continues to the
existing encoder. The detector takes the newest queued sample and drops stale
frames and results.

QOpenHD draws the most recent result over its primary video. Boxes follow the
video viewport and clear immediately on an empty result or when they expire.
The overlay is approximate in motion because detection and decoded video travel
independently. Detection supports the primary camera on the Zero 3W at
0° or 180° with horizontal and vertical flips. The overlay is advisory.

## Enable in QOpenHD

Open the **Video** sidebar and turn on **Object detection** below **Resolution/framerate**. The setting
appears when the connected Zero 3W Air unit has a supported primary camera and
its NPU runtime is available. The setting is saved to that camera profile and
defaults to Off. Turning it on or off applies during streaming.
**Detector** selects **YOLOv5n** or **NanoDet+**. **YOLO input size** offers
**320 Fast** or **640 Detail** when YOLO is selected. **Detect** offers
**All**, **People**, **Cars**, and **Items**. Items covers everyday COCO classes
such as backpacks, bottles, chairs and laptops. Cars selects the car class.
The selections are saved per camera and apply during streaming.

The Zero 3W image enables the Radxa NPU device tree overlay and provides RKNN
Lite2 and NumPy. The ARM64 OpenHD package provides the model and a systemd
socket that starts the worker on the first frame. The worker exits after five
seconds without frames. Existing OpenHD Ground forwards the detection traffic
through its normal telemetry channel.

## Model

Both YOLO INT8 models were converted from Rockchip's
[optimized YOLOv5n export](https://github.com/airockchip/rknn_model_zoo/blob/837db8e992815ff8647eadb709f07067f4bc3a71/examples/yolov5/README.md).
The [original ONNX file](https://ftrg.zbox.filez.com/v2/delivery/data/95f00b0fc900458ba134f8b180b3f7a1/examples/yolov5/yolov5n.onnx)
uses COCO classes. Its upstream [YOLOv5 source](https://github.com/airockchip/yolov5)
is GPL-3.0 licensed. The three 320 model detector heads have shapes
`[1, 255, 40, 40]`, `[1, 255, 20, 20]` and `[1, 255, 10, 10]`.
The packaged 320 model SHA-256 is
`3e0fbeb3adafbdec68b23fd9560cd3c89cb1b7aedaaf4ea67304b21c495b5198`.
The packaged 640 model SHA-256 is
`705a77aff89341b065dc05bd032ecdbd1c0f1555fbb8c8218a33947bf5f330df`.

To reproduce the model, run this command on an x86 Linux host with RKNN Toolkit2
1.6 and the Model Zoo calibration images available.

    python scripts/convert-openhd-yolov5n.py yolov5n.onnx rknn_model_zoo/datasets/COCO/coco_subset_20.txt yolov5n.rknn

For the 640 model, use the Model Zoo YOLOv5 converter with target `rk3566`
and dtype `i8`, and name the output `yolov5n-640.rknn`.

The alternate detector is the [OpenCV Zoo NanoDet-Plus 416 export](https://huggingface.co/opencv/object_detection_nanodet).
It uses the same COCO class indices as the YOLO models and ships with its Apache
2.0 license. The packaged model SHA-256 is
`adce436810917df5d380583b9cbf3995159f14660f057c7982eba4a4b036e113`.
Build its RK3566 INT8
variant with RKNN Toolkit2 1.6 and the same calibration images.

    python scripts/convert-openhd-nanodet.py object_detection_nanodet_2022nov.onnx rknn_model_zoo/datasets/COCO/coco_subset_20.txt nanodet-plus-416.rknn

## Measurements

Use the same camera signal, resolution, frame rate, codec and bitrate for A/B
measurements with the detector off and on. Compare OpenHD's capture FPS, TX FPS,
V4L2 sequence gaps and `capture-timestamp-to-output` p95. Check
`journalctl -u openhd-npu-detection` for RKNN and capture-to-result p50/p95.
Measure glass-to-glass latency separately with an optical test.

## Telemetry format

OpenHD Air sends MAVLink DATA96 type `0x44` from the onboard-computer component.
The payload begins with ASCII `OHD1`, followed by unsigned little-endian
width and height (16 bits each), Air capture age in milliseconds (16 bits),
the low 32 bits of the Air monotonic capture time in milliseconds, and a one-byte
box count. Each box contains a zero-based COCO class index, integer confidence
from 0 to 100, and normalized left, top, right and bottom (four uint16 values).
The width and height describe the full source video. There are at most eight
boxes per message. An empty result clears previous boxes.
