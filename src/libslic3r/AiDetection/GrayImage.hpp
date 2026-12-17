///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_GrayImage_hpp_
#define slic3r_AiDetection_GrayImage_hpp_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r { namespace ai {

// Bed-clear geometry (DETECTION-SPEC): every bed frame is normalized to 640x480 before ROI math.
constexpr int kBedFrameWidth  = 640;
constexpr int kBedFrameHeight = 480;

// 8-bit grayscale image, row-major.
struct GrayImage {
    int                   width  = 0;
    int                   height = 0;
    std::vector<uint8_t>  data;

    GrayImage() = default;
    GrayImage(int w, int h, uint8_t fill = 0)
        : width(w), height(h), data(size_t(w) * size_t(h), fill) {}

    bool empty() const { return width <= 0 || height <= 0 || data.size() != size_t(width) * size_t(height); }
    uint8_t  at(int x, int y) const { return data[size_t(y) * size_t(width) + size_t(x)]; }
    uint8_t& at(int x, int y)       { return data[size_t(y) * size_t(width) + size_t(x)]; }
};

// 8-bit RGB image, interleaved (3 bytes per pixel). Same layout libjpeg emits for JCS_RGB.
struct RGBImage {
    int                   width  = 0;
    int                   height = 0;
    std::vector<uint8_t>  data;

    RGBImage() = default;
    RGBImage(int w, int h, uint8_t fill = 0)
        : width(w), height(h), data(size_t(w) * size_t(h) * 3, fill) {}

    bool empty() const { return width <= 0 || height <= 0 || data.size() != size_t(width) * size_t(height) * 3; }
    const uint8_t* pixel(int x, int y) const { return &data[(size_t(y) * size_t(width) + size_t(x)) * 3]; }
    uint8_t*       pixel(int x, int y)       { return &data[(size_t(y) * size_t(width) + size_t(x)) * 3]; }
};

// Rec.601 integer luma: (77*r + 150*g + 29*b) >> 8 (77+150+29 == 256).
uint8_t   rgb_to_luma(uint8_t r, uint8_t g, uint8_t b);
GrayImage rgb_to_gray(const RGBImage& src);

// Bilinear resizes using the OpenCV INTER_LINEAR convention: dst center (dx+0.5) maps to
// src (dx+0.5) * (src_size / dst_size) - 0.5, source coordinates clamped at the edges.
// (cv2.resize(..., interpolation=cv2.INTER_LINEAR) in the Python reference.)
GrayImage resize_bilinear_gray(const GrayImage& src, int dst_w, int dst_h);
RGBImage  resize_bilinear_rgb(const RGBImage& src, int dst_w, int dst_h);

// 180 degree rotation: dst(x, y) = src(w - 1 - x, h - 1 - y).
GrayImage rotate180(const GrayImage& src);
// Same rotation for RGB8 frames (failure-detection snapshot preprocessing, design §1.3).
RGBImage  rotate180_rgb(const RGBImage& src);

// Bed ROI in 640x480-normalized pixels ("x,y,w,h"; empty = full bed frame).
struct Roi {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

// Parse "x,y,w,h". Empty text yields the full frame. Returns false on malformed input or
// an ROI that does not fit inside frame_w x frame_h (same assert as a3dp-bedgate-detect.py).
bool parse_bed_roi(const std::string& text, Roi& out, int frame_w = kBedFrameWidth, int frame_h = kBedFrameHeight);

// Crop the ROI out of src. Returns an empty GrayImage when the ROI does not fit.
GrayImage crop_roi(const GrayImage& src, const Roi& roi);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_GrayImage_hpp_
