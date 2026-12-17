///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "GrayImage.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace Slic3r { namespace ai {

uint8_t rgb_to_luma(uint8_t r, uint8_t g, uint8_t b)
{
    return uint8_t((77u * unsigned(r) + 150u * unsigned(g) + 29u * unsigned(b)) >> 8);
}

GrayImage rgb_to_gray(const RGBImage& src)
{
    GrayImage out;
    if (src.empty())
        return out;
    out.width  = src.width;
    out.height = src.height;
    out.data.resize(size_t(src.width) * size_t(src.height));
    const size_t n = out.data.size();
    const uint8_t* p = src.data.data();
    uint8_t* q = out.data.data();
    for (size_t i = 0; i < n; ++i, p += 3)
        q[i] = rgb_to_luma(p[0], p[1], p[2]);
    return out;
}

namespace {

// Bilinear tap for one axis following OpenCV INTER_LINEAR.
struct AxisTap {
    int   i0, i1;
    float w0, w1;
};

AxisTap axis_tap(int dst, int dst_size, int src_size)
{
    const float scale = float(src_size) / float(dst_size);
    const float f     = (float(dst) + 0.5f) * scale - 0.5f;
    int         i0    = int(std::floor(f));
    const float frac  = f - float(i0);
    int         i1    = i0 + 1;
    if (i0 < 0)        i0 = 0;
    if (i0 > src_size - 1) i0 = src_size - 1;
    if (i1 < 0)        i1 = 0;
    if (i1 > src_size - 1) i1 = src_size - 1;
    AxisTap t;
    t.i0 = i0;
    t.i1 = i1;
    t.w0 = 1.0f - frac;
    t.w1 = frac;
    return t;
}

} // namespace

GrayImage resize_bilinear_gray(const GrayImage& src, int dst_w, int dst_h)
{
    GrayImage out;
    if (src.empty() || dst_w <= 0 || dst_h <= 0)
        return out;
    out.width  = dst_w;
    out.height = dst_h;
    out.data.resize(size_t(dst_w) * size_t(dst_h));
    std::vector<AxisTap> tx(static_cast<size_t>(dst_w));
    for (int x = 0; x < dst_w; ++x)
        tx[size_t(x)] = axis_tap(x, dst_w, src.width);
    for (int y = 0; y < dst_h; ++y) {
        const AxisTap ty = axis_tap(y, dst_h, src.height);
        const uint8_t* row0 = &src.data[size_t(ty.i0) * size_t(src.width)];
        const uint8_t* row1 = &src.data[size_t(ty.i1) * size_t(src.width)];
        uint8_t*       dst  = &out.data[size_t(y) * size_t(dst_w)];
        for (int x = 0; x < dst_w; ++x) {
            const AxisTap& t = tx[size_t(x)];
            const float v = ty.w0 * (t.w0 * float(row0[t.i0]) + t.w1 * float(row0[t.i1])) +
                            ty.w1 * (t.w0 * float(row1[t.i0]) + t.w1 * float(row1[t.i1]));
            const float r = std::round(v);
            dst[x] = uint8_t(std::min(255.0f, std::max(0.0f, r)));
        }
    }
    return out;
}

RGBImage resize_bilinear_rgb(const RGBImage& src, int dst_w, int dst_h)
{
    RGBImage out;
    if (src.empty() || dst_w <= 0 || dst_h <= 0)
        return out;
    out.width  = dst_w;
    out.height = dst_h;
    out.data.resize(size_t(dst_w) * size_t(dst_h) * 3);
    std::vector<AxisTap> tx(static_cast<size_t>(dst_w));
    for (int x = 0; x < dst_w; ++x)
        tx[size_t(x)] = axis_tap(x, dst_w, src.width);
    for (int y = 0; y < dst_h; ++y) {
        const AxisTap ty = axis_tap(y, dst_h, src.height);
        const uint8_t* row0 = &src.data[size_t(ty.i0) * size_t(src.width) * 3];
        const uint8_t* row1 = &src.data[size_t(ty.i1) * size_t(src.width) * 3];
        uint8_t*       dst  = &out.data[size_t(y) * size_t(dst_w) * 3];
        for (int x = 0; x < dst_w; ++x) {
            const AxisTap& t = tx[size_t(x)];
            for (int c = 0; c < 3; ++c) {
                const float v = ty.w0 * (t.w0 * float(row0[size_t(t.i0) * 3 + c]) + t.w1 * float(row0[size_t(t.i1) * 3 + c])) +
                                ty.w1 * (t.w0 * float(row1[size_t(t.i0) * 3 + c]) + t.w1 * float(row1[size_t(t.i1) * 3 + c]));
                const float r = std::round(v);
                dst[size_t(x) * 3 + c] = uint8_t(std::min(255.0f, std::max(0.0f, r)));
            }
        }
    }
    return out;
}

GrayImage rotate180(const GrayImage& src)
{
    GrayImage out;
    if (src.empty())
        return out;
    out.width  = src.width;
    out.height = src.height;
    out.data.resize(src.data.size());
    const size_t n = src.data.size();
    for (size_t i = 0; i < n; ++i)
        out.data[n - 1 - i] = src.data[i];
    return out;
}

RGBImage rotate180_rgb(const RGBImage& src)
{
    RGBImage out;
    if (src.empty())
        return out;
    out.width  = src.width;
    out.height = src.height;
    out.data.resize(src.data.size());
    const size_t n = src.data.size();
    for (size_t i = 0; i < n; i += 3) {
        const size_t j = n - 3 - i;
        out.data[j + 0] = src.data[i + 0];
        out.data[j + 1] = src.data[i + 1];
        out.data[j + 2] = src.data[i + 2];
    }
    return out;
}

bool parse_bed_roi(const std::string& text, Roi& out, int frame_w, int frame_h)
{
    if (text.empty()) {
        out = Roi{0, 0, frame_w, frame_h};
        return true;
    }
    int parts[4] = {0, 0, 0, 0};
    const char* s = text.c_str();
    char* end = nullptr;
    for (int i = 0; i < 4; ++i) {
        // Parse one signed integer, then expect ',' or string end.
        long v = std::strtol(s, &end, 10);
        if (end == s)
            return false;
        if (v < -100000 || v > 100000)
            return false;
        parts[i] = int(v);
        s = end;
        if (i < 3) {
            if (*s != ',')
                return false;
            ++s;
        }
    }
    if (*s != '\0')
        return false;
    if (parts[0] < 0 || parts[1] < 0 || parts[2] <= 0 || parts[3] <= 0 ||
        parts[0] + parts[2] > frame_w || parts[1] + parts[3] > frame_h)
        return false;
    out = Roi{parts[0], parts[1], parts[2], parts[3]};
    return true;
}

GrayImage crop_roi(const GrayImage& src, const Roi& roi)
{
    GrayImage out;
    if (src.empty() || roi.x < 0 || roi.y < 0 || roi.w <= 0 || roi.h <= 0 ||
        roi.x + roi.w > src.width || roi.y + roi.h > src.height)
        return out;
    out.width  = roi.w;
    out.height = roi.h;
    out.data.resize(size_t(roi.w) * size_t(roi.h));
    for (int y = 0; y < roi.h; ++y) {
        const uint8_t* row = &src.data[size_t(roi.y + y) * size_t(src.width) + size_t(roi.x)];
        std::memcpy(&out.data[size_t(y) * size_t(roi.w)], row, size_t(roi.w));
    }
    return out;
}

}} // namespace Slic3r::ai
