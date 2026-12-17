#!/usr/bin/env python3
"""Generate the offline YOLO postprocess fixture under tests/data/ai/.

Pure stdlib (no numpy in the dev container). The tensor is a synthetic
[1, 7, 8400] float32 output (4 box coords + 3 class scores, channel-major,
little-endian) matching the deployed failure model (opset12, imgsz 640,
3 classes spaghetti/stringing/zits). The expected detections are computed
with the same rules as the Python reference
(print-monitoring/monitor-pi5/a3dp_pi5_detector.py:98-107):

    a = outs[0][0]                       # [4+nc, 8400]
    cls = a[4:, :]; cls_ids = argmax(cls); confs = max(cls)
    keep = confs > conf_thresh; order = argsort(-confs[keep])[:10]
    (no NMS)

Run from the repo root:  python3 tests/ai_detection/gen_fixtures.py
"""
import os
import random
import struct

CHANNELS = 7
ANCHORS = 8400
NUM_CLASSES = 3
SEED = 20261217
OUT_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "data", "ai")


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def build_tensor():
    rng = random.Random(SEED)
    rows = [[0.0] * ANCHORS for _ in range(CHANNELS)]
    for c in range(CHANNELS):
        row = rows[c]
        if c < 4:
            for i in range(ANCHORS):
                row[i] = f32(rng.uniform(0.0, 640.0))
        else:
            for i in range(ANCHORS):
                row[i] = f32(rng.uniform(0.0, 0.2))

    def put(anchor, cls_scores, box):
        for c in range(4):
            rows[c][anchor] = f32(box[c])
        for k in range(NUM_CLASSES):
            rows[4 + k][anchor] = f32(cls_scores[k])

    # Named anchors exercising every postprocess branch.
    put(100, (0.94, 0.05, 0.01), (10.0, 20.5, 300.0, 400.25))    # top-1: spaghetti 0.94
    put(57, (0.02, 0.825, 0.03), (300.0, 200.0, 500.0, 450.0))   # stringing 0.825
    put(2000, (0.30, 0.10, 0.05), (1.0, 2.0, 3.0, 4.0))          # exactly 0.30 -> excluded (strict >)
    put(3000, (0.2999999, 0.01, 0.47), (11.0, 12.0, 13.0, 14.0)) # zits 0.47 (cls2 in top-10)
    put(500, (0.60, 0.10, 0.60), (100.0, 100.0, 200.0, 200.0))   # tie cls0/cls2 -> argmax picks cls0
    for k in range(12):                                           # 12 above thresh -> top-10 truncation
        anchor = 4000 + k
        put(anchor, (0.45 - 0.01 * k, 0.05, 0.02),
            (float(anchor % 640), float(anchor // 640), float(anchor % 640 + 32), float(anchor // 640 + 32)))
    put(6000, (0.25, 0.29, 0.28), (5.0, 6.0, 7.0, 8.0))           # below threshold
    return rows


def reference_postprocess(rows, conf_thresh):
    confs = []
    cls_ids = []
    for i in range(ANCHORS):
        best_cls = 0
        best_conf = rows[4][i]
        for c in range(1, NUM_CLASSES):
            v = rows[4 + c][i]
            if v > best_conf:  # numpy argmax: first maximum wins
                best_conf = v
                best_cls = c
        confs.append(best_conf)
        cls_ids.append(best_cls)
    keep = [i for i in range(ANCHORS) if confs[i] > conf_thresh]
    keep.sort(key=lambda i: (-confs[i], i))
    out = []
    for i in keep[:10]:
        out.append((cls_ids[i], confs[i], [rows[0][i], rows[1][i], rows[2][i], rows[3][i]]))
    return out


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    rows = build_tensor()
    raw = os.path.join(OUT_DIR, "yolo_postprocess_fixture.f32")
    with open(raw, "wb") as f:
        for row in rows:
            f.write(struct.pack("<%df" % ANCHORS, *row))
    expected = os.path.join(OUT_DIR, "yolo_postprocess_expected.txt")
    with open(expected, "w", newline="\n") as f:
        for thresh in (0.30, 0.45):
            f.write("# conf_thresh=%.2f\n" % thresh)
            for cls, conf, box in reference_postprocess(rows, thresh):
                f.write("%d %.9g %.9g %.9g %.9g %.9g\n" % (cls, conf, box[0], box[1], box[2], box[3]))
    print("wrote", raw, os.path.getsize(raw), "bytes")
    print("wrote", expected, os.path.getsize(expected), "bytes")


if __name__ == "__main__":
    main()
