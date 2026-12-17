#!/usr/bin/env python3
"""Record the Python onnxruntime reference detections for the YOLO session parity test.

Mirrors the fleet reference pipeline 1:1 (print-monitoring/monitor-pi5/a3dp_pi5_detector.py
onnx_detect()): cv2.imread -> cv2.resize((640,640), INTER_LINEAR) (plain resize, no letterbox)
-> BGR->RGB -> /255 float32 -> NCHW -> onnxruntime CPU -> outs[0][0] [4+nc, 8400]
-> class argmax over a[4:,:] -> conf > conf_thres -> top-10 by conf, no NMS.

Usage:
    python3 tests/ai_detection/gen_parity_reference.py
Writes tests/data/ai/yolo_parity_expected.json (checked into the repo; the C++ test reads it).
"""
import json
import hashlib
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
DATA = REPO / "tests" / "data" / "ai"
MODEL = REPO / "resources" / "ai" / "models" / "failure-yolo11n.onnx"
CONF_THRES = 0.30
FRAMES = ["parity_img_32.jpg", "parity_img_57.jpg", "parity_img_00.jpg"]


def run(path, sess, input_name):
    import cv2

    img = cv2.imread(str(path))
    if img is None:
        raise RuntimeError(f"cv2.imread failed: {path}")
    x = cv2.resize(img, (640, 640), interpolation=cv2.INTER_LINEAR)
    x = cv2.cvtColor(x, cv2.COLOR_BGR2RGB).astype(np.float32) / 255.0
    x = np.transpose(x, (2, 0, 1))[np.newaxis]
    outs = sess.run(None, {input_name: x})
    a = np.asarray(outs[0])[0]
    if a.ndim != 2 or a.shape[0] < 5:
        raise RuntimeError(f"unexpected output layout {a.shape}")
    cls = a[4:, :]
    cls_ids = cls.argmax(axis=0)
    confs = cls.max(axis=0)
    keep = np.where(confs > CONF_THRES)[0]
    order = keep[np.argsort(-confs[keep])][:10]
    dets = [
        {
            "cls": int(cls_ids[i]),
            "conf": float(confs[i]),
            "box": [float(v) for v in a[:4, i]],
        }
        for i in order
    ]
    return dets, [int(v) for v in img.shape]


def main():
    import onnxruntime as ort

    sess = ort.InferenceSession(str(MODEL), providers=["CPUExecutionProvider"])
    inp = sess.get_inputs()[0]
    outp = sess.get_outputs()[0]
    h = hashlib.sha256(MODEL.read_bytes()).hexdigest()
    out = {
        "model": "failure-yolo11n.onnx",
        "model_sha256": h,
        "model_bytes": MODEL.stat().st_size,
        "onnxruntime_python_version": ort.__version__,
        "conf_threshold": CONF_THRES,
        "input_name": inp.name,
        "input_shape": list(inp.shape),
        "output_name": outp.name,
        "output_shape": list(outp.shape),
        "classes": ["spaghetti", "stringing", "zits"],
        "frames": {},
    }
    for name in FRAMES:
        dets, shape = run(DATA / name, sess, inp.name)
        out["frames"][name] = {"orig_shape": shape, "detections": dets}
        top = f" cls={dets[0]['cls']} conf={dets[0]['conf']:.4f}" if dets else " no detections"
        print(f"{name}: {len(dets)} detections (> {CONF_THRES});{top}")
    (DATA / "yolo_parity_expected.json").write_text(json.dumps(out, indent=2) + "\n")
    print("wrote", DATA / "yolo_parity_expected.json")


if __name__ == "__main__":
    main()
