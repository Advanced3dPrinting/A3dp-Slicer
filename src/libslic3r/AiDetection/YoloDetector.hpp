///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_YoloDetector_hpp_
#define slic3r_AiDetection_YoloDetector_hpp_

#include "GrayImage.hpp"

#include <cstddef>
#include <vector>

namespace Slic3r { namespace ai {

// Port of the fleet's Python reference (print-monitoring/monitor-pi5/a3dp_pi5_detector.py:79-108,
// design §1.4):
//   img -> cv2.resize((640, 640), INTER_LINEAR) (plain resize, NOT letterbox)
//       -> BGR->RGB -> /255.0 float32 -> NCHW [1, 3, 640, 640]
//   outs[0] shape [1, 4+nc, 8400]: class scores a[4:,:], argmax per anchor, keep conf > thresh,
//   top-10 by conf, NO NMS.
// The cv2 pipeline reads BGR then converts to RGB, so the network input planes are R,G,B in
// that order; our decoder already yields RGB, hence no channel swap here.
// No ONNX Runtime in this phase — the caller supplies the output tensor (phase 3 wires ORT).

constexpr int kYoloInputSize      = 640;
constexpr int kYoloMaxDetections  = 10;
constexpr int kYoloNumClasses     = 3; // 0 = spaghetti, 1 = stringing, 2 = zits
constexpr int kYoloOutputChannels = 4 + kYoloNumClasses; // 7
constexpr int kYoloNumAnchors     = 8400;

struct YoloDetection {
    int   cls  = -1;
    float conf = 0.0f;
    float box[4] = {0.0f, 0.0f, 0.0f, 0.0f}; // a[0:4, anchor] as emitted (xyxy @ 640), no rescale
};

// Resize to 640x640 (INTER_LINEAR), RGB -> /255.0 float32, planar NCHW. Returns a buffer of
// 3 * 640 * 640 floats (empty on bad input).
std::vector<float> yolo_preprocess(const RGBImage& src);

// Postprocess a raw float32 output tensor laid out channel-major [4+nc, anchors]
// (outs[0][0] of shape [1, 4+nc, 8400] with nc = kYoloNumClasses). Detections sorted by
// descending confidence (ties keep the lower anchor index), at most kYoloMaxDetections.
std::vector<YoloDetection> yolo_postprocess(const float* output, int channels, int anchors, float conf_thresh);
std::vector<YoloDetection> yolo_postprocess(const std::vector<float>& output, int channels, int anchors, float conf_thresh);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_YoloDetector_hpp_
