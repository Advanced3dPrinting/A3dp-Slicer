#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/AiDetection/GrayImage.hpp"
#include "libslic3r/AiDetection/YoloDetector.hpp"

#include <cstdlib>

using namespace Slic3r::ai;

TEST_CASE("GrayImage: Rec.601 integer luma", "[ai][imageops]")
{
    REQUIRE(rgb_to_luma(0, 0, 0) == 0);
    REQUIRE(rgb_to_luma(255, 255, 255) == 255);
    // Pure grays stay identical: (77+150+29)*v>>8 == v.
    for (int v = 0; v <= 255; v += 17)
        REQUIRE(rgb_to_luma(uint8_t(v), uint8_t(v), uint8_t(v)) == uint8_t(v));
    // Pure primaries: r->77*255>>8=76, g->150*255>>8=149, b->29*255>>8=28.
    REQUIRE(rgb_to_luma(255, 0, 0) == 76);
    REQUIRE(rgb_to_luma(0, 255, 0) == 149);
    REQUIRE(rgb_to_luma(0, 0, 255) == 28);

    RGBImage rgb(2, 1);
    rgb.pixel(0, 0)[0] = 255; rgb.pixel(0, 0)[1] = 0;   rgb.pixel(0, 0)[2] = 0;
    rgb.pixel(1, 0)[0] = 0;   rgb.pixel(1, 0)[1] = 255; rgb.pixel(1, 0)[2] = 0;
    const GrayImage g = rgb_to_gray(rgb);
    REQUIRE(g.width == 2);
    REQUIRE(g.height == 1);
    REQUIRE(g.at(0, 0) == 76);
    REQUIRE(g.at(1, 0) == 149);
}

TEST_CASE("GrayImage: bilinear resize preserves constants and geometry", "[ai][imageops]")
{
    // Resizing a uniform image must keep the exact value.
    GrayImage flat(37, 23, 173);
    GrayImage r = resize_bilinear_gray(flat, 640, 480);
    REQUIRE(r.width == 640);
    REQUIRE(r.height == 480);
    REQUIRE(r.data.size() == size_t(640) * 480);
    for (uint8_t v : r.data)
        REQUIRE(v == 173);

    // Upscale a 2x2 checker to 4x4: corners stay at source values.
    GrayImage tiny(2, 2, 0);
    tiny.at(0, 0) = 0;   tiny.at(1, 0) = 255;
    tiny.at(0, 1) = 255; tiny.at(1, 1) = 0;
    GrayImage up = resize_bilinear_gray(tiny, 4, 4);
    REQUIRE(up.at(0, 0) == 0);
    REQUIRE(up.at(3, 0) == 255);
    REQUIRE(up.at(0, 3) == 255);
    REQUIRE(up.at(3, 3) == 0);

    // Same-size resize is a no-op.
    GrayImage ramp(64, 48);
    for (int y = 0; y < 48; ++y)
        for (int x = 0; x < 64; ++x)
            ramp.at(x, y) = uint8_t((x + y * 2) & 0xFF);
    GrayImage same = resize_bilinear_gray(ramp, 64, 48);
    REQUIRE(same.data == ramp.data);

    // Downscale 1280x960 -> 640x480: 2x2 corners become single output pixels.
    GrayImage big(1280, 960, 42);
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 2; ++x) {
            big.at(x, y)             = 200;
            big.at(1279 - x, y)      = 200;
            big.at(x, 959 - y)       = 200;
            big.at(1279 - x, 959 - y) = 200;
        }
    GrayImage down = resize_bilinear_gray(big, 640, 480);
    REQUIRE(down.width == 640);
    REQUIRE(down.height == 480);
    REQUIRE(down.at(0, 0) == 200);
    REQUIRE(down.at(639, 0) == 200);
    REQUIRE(down.at(0, 479) == 200);
    REQUIRE(down.at(639, 479) == 200);
    REQUIRE(down.at(320, 240) == 42);

    // Bad inputs give empty images, never crash.
    REQUIRE(resize_bilinear_gray(GrayImage(), 640, 480).empty());
    REQUIRE(resize_bilinear_gray(flat, 0, 480).empty());
}

TEST_CASE("GrayImage: bilinear RGB resize for the 640 input", "[ai][imageops]")
{
    RGBImage img(1280, 960);
    for (int y = 0; y < 960; ++y)
        for (int x = 0; x < 1280; ++x) {
            uint8_t* p = img.pixel(x, y);
            p[0] = 255; p[1] = 128; p[2] = 0;
        }
    const RGBImage out = resize_bilinear_rgb(img, kYoloInputSize, kYoloInputSize);
    REQUIRE(out.width == 640);
    REQUIRE(out.height == 640);
    REQUIRE(out.data.size() == size_t(640) * 640 * 3);
    const uint8_t* p = out.pixel(320, 320);
    REQUIRE(p[0] == 255);
    REQUIRE(p[1] == 128);
    REQUIRE(p[2] == 0);
}

TEST_CASE("GrayImage: rotate180 maps (x,y) to (w-1-x, h-1-y)", "[ai][imageops]")
{
    GrayImage img(kBedFrameWidth, kBedFrameHeight, 10);
    img.at(12, 34) = 250;
    const GrayImage rot = rotate180(img);
    REQUIRE(rot.width == kBedFrameWidth);
    REQUIRE(rot.height == kBedFrameHeight);
    REQUIRE(rot.at(kBedFrameWidth - 1 - 12, kBedFrameHeight - 1 - 34) == 250);
    REQUIRE(rot.at(12, 34) == 10);
    // Involution.
    const GrayImage twice = rotate180(rot);
    REQUIRE(twice.data == img.data);
    REQUIRE(rotate180(GrayImage()).empty());
}

TEST_CASE("GrayImage: ROI parse and crop", "[ai][imageops]")
{
    Roi roi;
    REQUIRE(parse_bed_roi("", roi));
    REQUIRE(roi.x == 0);
    REQUIRE(roi.y == 0);
    REQUIRE(roi.w == kBedFrameWidth);
    REQUIRE(roi.h == kBedFrameHeight);

    REQUIRE(parse_bed_roi("100,50,200,150", roi));
    REQUIRE(roi.x == 100);
    REQUIRE(roi.y == 50);
    REQUIRE(roi.w == 200);
    REQUIRE(roi.h == 150);

    // Malformed / out-of-bounds ROIs are rejected (a3dp-bedgate-detect.py asserts the same).
    REQUIRE_FALSE(parse_bed_roi("1,2,3", roi));
    REQUIRE_FALSE(parse_bed_roi("a,b,c,d", roi));
    REQUIRE_FALSE(parse_bed_roi("1,2,3,4,5", roi));
    REQUIRE_FALSE(parse_bed_roi("-1,0,10,10", roi));
    REQUIRE_FALSE(parse_bed_roi("0,0,0,10", roi));
    REQUIRE_FALSE(parse_bed_roi("600,0,100,10", roi));
    REQUIRE_FALSE(parse_bed_roi("0,470,10,20", roi));

    GrayImage img(kBedFrameWidth, kBedFrameHeight, 0);
    img.at(100, 60) = 200;   // inside ROI (100,50,200,150)
    img.at(50, 60) = 99;     // outside
    const GrayImage crop = crop_roi(img, Roi{100, 50, 200, 150});
    REQUIRE(crop.width == 200);
    REQUIRE(crop.height == 150);
    REQUIRE(crop.at(0, 10) == 200);
    REQUIRE(crop.at(5, 10) == 0);

    // Crop outside bounds fails cleanly.
    REQUIRE(crop_roi(img, Roi{600, 0, 100, 10}).empty());
    REQUIRE(crop_roi(GrayImage(), Roi{0, 0, 10, 10}).empty());
}
