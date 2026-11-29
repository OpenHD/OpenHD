#!/usr/bin/env python3
"""Zero 3W RKNN worker. The camera pipeline never waits on this process."""

import logging
import os
import select
import socket
import struct
import sys
import time
from pathlib import Path

import numpy as np


RESULT_SOCKET = "/run/openhd-npu-results.sock"
FRAME_HEADER = struct.Struct("<4sQ4HB")
RESULT_HEADER = struct.Struct("<Q4sHHHIB")
BOX = struct.Struct("<BBHHHH")
MAGIC = b"OHD1"
MODELS = {
    0: (320, "yolov5n.rknn"),
    1: (640, "yolov5n-640.rknn"),
    2: (416, "nanodet-plus-416.rknn"),
}
FILTERS = (slice(None), slice(0, 1), slice(2, 3), slice(24, None))
MIN_SCORE = 0.35
MAX_BOXES = 8
MAX_FRAME_BYTES = FRAME_HEADER.size + 640 * 360 * 3 // 2
ANCHORS = (
    np.array(((10, 13), (16, 30), (33, 23))),
    np.array(((30, 61), (62, 45), (59, 119))),
    np.array(((116, 90), (156, 198), (373, 326))),
)


def unpack_frame(packet):
    if len(packet) < FRAME_HEADER.size:
        return None
    magic, captured_ms, width, height, sample_width, sample_height, flags = (
        FRAME_HEADER.unpack_from(packet)
    )
    orientation = flags & 15
    model = (flags >> 4) & 3
    class_filter = flags >> 6
    if model not in MODELS:
        return None
    limit = MODELS[model][0]
    pixels = sample_width * sample_height
    if (
        magic != MAGIC or not width or not height or orientation not in (0, 1, 2, 3, 8, 9, 10, 11)
        or not 2 <= sample_width <= limit or not 2 <= sample_height <= limit
        or (model != 0 and min(sample_width, sample_height) > 360)
        or sample_width % 2 or sample_height % 2
        or len(packet) != FRAME_HEADER.size + pixels * 3 // 2
    ):
        return None
    age_ms = time.monotonic_ns() // 1_000_000 - captured_ms
    if not 0 <= age_ms <= 200:
        return None
    nv12 = np.frombuffer(packet, np.uint8, offset=FRAME_HEADER.size)
    return (captured_ms, width, height, sample_width, sample_height, orientation,
            model, class_filter, nv12)


def prepare_input(nv12, width, height, sample_width, sample_height, orientation=0,
                  model_size=320):
    pixels = sample_width * sample_height
    y = nv12[:pixels].reshape(sample_height, sample_width).astype(np.int32)
    uv = nv12[pixels:].reshape(sample_height // 2, sample_width // 2, 2)
    uv = uv.repeat(2, axis=0).repeat(2, axis=1).astype(np.int32) - 128
    u, v = uv[:, :, 0], uv[:, :, 1]
    # BT.709 limited range for HD, BT.601 limited range for SD.
    rv, gu, gv, bu = (459, 55, 136, 541) if height >= 720 else (409, 100, 208, 516)
    y = np.maximum(y - 16, 0) * 298
    rgb = np.stack((y + rv * v, y - gu * u - gv * v, y + bu * u), axis=-1)
    rgb = np.clip((rgb + 128) >> 8, 0, 255).astype(np.uint8)
    # A half turn reverses both axes. The low bits are MPP's horizontal
    # and vertical flip settings and commute with the half turn.
    flips = (orientation & 3) ^ (3 if orientation & 8 else 0)
    if flips & 1:
        rgb = rgb[:, ::-1]
    if flips & 2:
        rgb = rgb[::-1]

    scale = model_size / max(width, height)
    content_width = max(1, round(width * scale))
    content_height = max(1, round(height * scale))
    left = (model_size - content_width) // 2
    top = (model_size - content_height) // 2
    cols = (np.arange(content_width) * sample_width) // content_width
    rows = (np.arange(content_height) * sample_height) // content_height
    image = np.full((1, model_size, model_size, 3), 114, np.uint8)
    image[0, top:top + content_height, left:left + content_width] = rgb[
        rows[:, None], cols
    ]
    return image, np.array((left, top) * 2), np.array((content_width, content_height) * 2)


def decode(outputs, offset, extent, model_size=320, class_filter=0):
    candidates = []
    # Rockchip's optimized YOLOv5n exposes three post-sigmoid detection heads.
    if outputs is None or len(outputs) != 3:
        raise RuntimeError("Expected three YOLOv5n RKNN outputs")
    for output, stride, anchors in zip(outputs, (8, 16, 32), ANCHORS):
        grid = model_size // stride
        if output.shape != (1, 255, grid, grid):
            raise RuntimeError(f"Unexpected YOLOv5n output {output.shape}")
        head = output.reshape(3, 85, grid, grid).transpose(0, 2, 3, 1)
        anchor, row, col = np.where(head[..., 4] >= MIN_SCORE)
        predictions = head[anchor, row, col]
        selected = FILTERS[class_filter]
        classes = predictions[:, 5:][:, selected].argmax(axis=1) + (selected.start or 0)
        scores = predictions[:, 4] * predictions[np.arange(classes.size), 5 + classes]
        keep = scores >= MIN_SCORE
        centers = (predictions[keep, :2] * 2 - 0.5
                   + np.column_stack((col[keep], row[keep]))) * stride
        halves = (predictions[keep, 2:4] * 2) ** 2 * anchors[anchor[keep]] / 2
        boxes = np.column_stack((centers - halves, centers + halves))
        boxes = np.clip((boxes - offset) / extent, 0.0, 1.0)
        candidates.extend(zip(scores[keep], classes[keep], boxes))

    return suppress_duplicates(candidates)


def decode_nanodet(outputs, offset, extent, class_filter=0):
    if outputs is None or len(outputs) != 6:
        raise RuntimeError("Expected six NanoDet-Plus RKNN outputs")
    selected = FILTERS[class_filter]
    candidates = []
    for scores, regression, stride in zip(outputs[:3], outputs[3:], (8, 16, 32)):
        grid = 416 // stride
        if scores.shape != (1, grid * grid, 80) or regression.shape != (1, grid * grid, 32):
            raise RuntimeError(f"Unexpected NanoDet-Plus output {scores.shape}/{regression.shape}")
        classes = scores[0, :, selected].argmax(axis=1) + (selected.start or 0)
        confidence = scores[0, np.arange(grid * grid), classes]
        keep = np.flatnonzero(confidence >= MIN_SCORE)
        distances = regression[0, keep].reshape(-1, 4, 8)
        weights = np.exp(distances - distances.max(axis=2, keepdims=True))
        distances = (weights @ np.arange(8)) * stride / weights.sum(axis=2)
        centers = np.column_stack((keep % grid, keep // grid)) * stride + (stride - 1) / 2
        boxes = np.column_stack((centers - distances[:, :2], centers + distances[:, 2:]))
        boxes = np.clip((boxes - offset) / extent, 0.0, 1.0)
        candidates.extend(zip(confidence[keep], classes[keep], boxes))
    return suppress_duplicates(candidates)


def suppress_duplicates(candidates):
    detections = []
    for score, class_id, box in sorted(candidates, key=lambda item: -item[0])[:300]:
        if box[2] <= box[0] or box[3] <= box[1]:
            continue
        if any(class_id == previous_class and overlap(box, previous_box) > 0.45
               for _, previous_class, previous_box in detections):
            continue
        detections.append((score, class_id, box))
        if len(detections) == MAX_BOXES:
            break
    return detections


def overlap(first, second):
    wh = np.maximum(0, np.minimum(first[2:], second[2:]) - np.maximum(first[:2], second[:2]))
    intersection = wh.prod()
    return intersection / ((first[2:] - first[:2]).prod()
                           + (second[2:] - second[:2]).prod() - intersection)


def pack_result(captured_ms, width, height, detections):
    payload = bytearray(RESULT_HEADER.pack(
        captured_ms, MAGIC, width, height, 0, 0, len(detections)
    ))
    for score, class_id, box in detections:
        payload.extend(BOX.pack(
            class_id, round(float(np.clip(score, 0, 1)) * 100),
            *(int(round(value * 65535)) for value in box),
        ))
    return payload


def receive_latest(source):
    packet = source.recv(MAX_FRAME_BYTES + 1)
    # Inference takes arbitrarily long. Drop queued history before each run.
    for _ in range(8):
        try:
            packet = source.recv(MAX_FRAME_BYTES + 1, socket.MSG_DONTWAIT)
        except BlockingIOError:
            break
    return unpack_frame(packet)


def run(model_path):
    from rknnlite.api import RKNNLite

    if os.environ.get("LISTEN_PID") != str(os.getpid()) or os.environ.get("LISTEN_FDS") != "1":
        raise RuntimeError("Start the detector through openhd-npu-detection.socket")
    runtime = None
    active_model = None
    try:
        with socket.socket(fileno=3) as source, socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sink:
            sink.setblocking(False)
            logging.info("Zero 3W object detector ready")
            last_log = time.monotonic()
            inference_ms, ages_ms = [], []
            while True:
                if not select.select([source], [], [], 5)[0]:
                    return
                frame = receive_latest(source)
                if frame is None:
                    continue
                (captured_ms, width, height, sample_width, sample_height,
                 orientation, model, class_filter, nv12) = frame
                model_size, filename = MODELS[model]
                if model != active_model:
                    if runtime is not None:
                        runtime.release()
                    runtime = RKNNLite()
                    path = str(Path(model_path).with_name(filename))
                    if runtime.load_rknn(path) != 0 or runtime.init_runtime() != 0:
                        raise RuntimeError(f"RKNN initialization failed for {filename}")
                    active_model = model
                    inference_ms.clear()
                    ages_ms.clear()
                    last_log = time.monotonic()
                    logging.info("Using %s (%d × %d)", filename, model_size, model_size)
                    if time.monotonic_ns() // 1_000_000 - captured_ms > 200:
                        continue
                image, offset, extent = prepare_input(
                    nv12, width, height, sample_width, sample_height, orientation, model_size
                )
                if model == 2:
                    image = np.ascontiguousarray(image[..., ::-1])
                start = time.monotonic()
                outputs = runtime.inference(inputs=[image], data_format=["nhwc"])
                inference_ms.append((time.monotonic() - start) * 1000)
                if model == 2:
                    detections = decode_nanodet(outputs, offset, extent, class_filter)
                else:
                    detections = decode(outputs, offset, extent, model_size, class_filter)
                age = time.monotonic_ns() // 1_000_000 - captured_ms
                ages_ms.append(age)
                if age <= 350:
                    try:
                        sink.sendto(pack_result(captured_ms, width, height, detections),
                                    RESULT_SOCKET)
                    except (BlockingIOError, ConnectionRefusedError, FileNotFoundError):
                        pass
                if time.monotonic() - last_log >= 5:
                    logging.info("Detection frames=%d RKNN p50/p95=%.1f/%.1f ms "
                                 "capture-to-result p50/p95=%.1f/%.1f ms",
                                 len(ages_ms), *np.percentile(inference_ms, (50, 95)),
                                 *np.percentile(ages_ms, (50, 95)))
                    last_log = time.monotonic()
                    inference_ms.clear()
                    ages_ms.clear()
    finally:
        if runtime is not None:
            runtime.release()


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    if len(sys.argv) != 2:
        sys.exit("Usage: openhd-npu-detection.py MODEL.rknn")
    run(sys.argv[1])
