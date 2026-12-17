///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "YoloDetector.hpp"

#include <algorithm>

namespace Slic3r { namespace ai {

std::vector<float> yolo_preprocess(const RGBImage& src)
{
    if (src.empty())
        return {};
    const RGBImage resized = resize_bilinear_rgb(src, kYoloInputSize, kYoloInputSize);
    if (resized.empty())
        return {};
    const size_t plane = size_t(kYoloInputSize) * size_t(kYoloInputSize);
    std::vector<float> out(plane * 3);
    const uint8_t* p = resized.data.data();
    for (size_t i = 0; i < plane; ++i, p += 3) {
        out[0 * plane + i] = float(p[0]) / 255.0f; // R
        out[1 * plane + i] = float(p[1]) / 255.0f; // G
        out[2 * plane + i] = float(p[2]) / 255.0f; // B
    }
    return out;
}

std::vector<YoloDetection> yolo_postprocess(const float* output, int channels, int anchors, float conf_thresh)
{
    std::vector<YoloDetection> dets;
    if (!output || channels < 5 || anchors <= 0)
        return dets;

    const int nc = channels - 4;
    struct Cand {
        int   anchor;
        int   cls;
        float conf;
    };
    std::vector<Cand> keep;
    keep.reserve(size_t(anchors));
    for (int i = 0; i < anchors; ++i) {
        int   best_cls  = 0;
        float best_conf = output[size_t(4) * size_t(anchors) + size_t(i)];
        for (int c = 1; c < nc; ++c) {
            const float v = output[size_t(4 + c) * size_t(anchors) + size_t(i)];
            if (v > best_conf) { // first maximum wins, matching numpy argmax
                best_conf = v;
                best_cls  = c;
            }
        }
        if (best_conf > conf_thresh)
            keep.push_back(Cand{i, best_cls, best_conf});
    }

    std::stable_sort(keep.begin(), keep.end(), [](const Cand& a, const Cand& b) { return a.conf > b.conf; });
    if (keep.size() > size_t(kYoloMaxDetections))
        keep.resize(size_t(kYoloMaxDetections));

    dets.reserve(keep.size());
    for (const Cand& c : keep) {
        YoloDetection d;
        d.cls  = c.cls;
        d.conf = c.conf;
        for (int k = 0; k < 4; ++k)
            d.box[k] = output[size_t(k) * size_t(anchors) + size_t(c.anchor)];
        dets.push_back(d);
    }
    return dets;
}

std::vector<YoloDetection> yolo_postprocess(const std::vector<float>& output, int channels, int anchors, float conf_thresh)
{
    if (output.size() != size_t(channels) * size_t(anchors))
        return {};
    return yolo_postprocess(output.data(), channels, anchors, conf_thresh);
}

}} // namespace Slic3r::ai
