#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/AiDetection/YoloDetector.hpp"
#include "libslic3r/AiDetection/GrayImage.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r::ai;

namespace {

std::string data_path(const std::string& name)
{
    return std::string(TEST_DATA_DIR) + "/ai/" + name;
}

// Expected detections recorded by tests/ai_detection/gen_fixtures.py:
// lines "# conf_thresh=X" separate blocks; rows are "cls conf x1 y1 x2 y2".
std::vector<std::vector<YoloDetection>> load_expected()
{
    std::ifstream f(data_path("yolo_postprocess_expected.txt"));
    REQUIRE(f.good());
    std::vector<std::vector<YoloDetection>> blocks;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty())
            continue;
        if (line[0] == '#') {
            blocks.push_back({});
            continue;
        }
        std::istringstream ss(line);
        YoloDetection d;
        REQUIRE(ss >> d.cls >> d.conf >> d.box[0] >> d.box[1] >> d.box[2] >> d.box[3]);
        blocks.back().push_back(d);
    }
    return blocks;
}

std::vector<float> load_tensor()
{
    std::ifstream f(data_path("yolo_postprocess_fixture.f32"), std::ios::binary);
    REQUIRE(f.good());
    f.seekg(0, std::ios::end);
    const std::streamoff bytes = f.tellg();
    f.seekg(0, std::ios::beg);
    REQUIRE(bytes == std::streamoff(kYoloOutputChannels * kYoloNumAnchors * 4));
    std::vector<float> t(size_t(kYoloOutputChannels) * size_t(kYoloNumAnchors));
    f.read(reinterpret_cast<char*>(t.data()), std::streamsize(t.size() * sizeof(float)));
    REQUIRE(f.good());
    return t;
}

void require_same_detections(const std::vector<YoloDetection>& got, const std::vector<YoloDetection>& want)
{
    REQUIRE(got.size() == want.size());
    for (size_t i = 0; i < got.size(); ++i) {
        REQUIRE(got[i].cls == want[i].cls);
        REQUIRE(got[i].conf == Approx(want[i].conf).margin(1e-5));
        for (int k = 0; k < 4; ++k)
            REQUIRE(got[i].box[k] == Approx(want[i].box[k]).margin(1e-4));
    }
}

} // namespace

TEST_CASE("YoloDetector: preprocess is 640x640 RGB /255 NCHW", "[ai][yolo]")
{
    // Solid red 640x640 -> plane 0 == 1.0, planes 1,2 == 0 (RGB order, not BGR).
    RGBImage red(kYoloInputSize, kYoloInputSize);
    for (int i = 0; i < kYoloInputSize * kYoloInputSize; ++i) {
        red.data[size_t(i) * 3 + 0] = 255;
        red.data[size_t(i) * 3 + 1] = 0;
        red.data[size_t(i) * 3 + 2] = 0;
    }
    const std::vector<float> t = yolo_preprocess(red);
    const size_t plane = size_t(kYoloInputSize) * kYoloInputSize;
    REQUIRE(t.size() == plane * 3);
    REQUIRE(t[0 * plane + 0] == Approx(1.0f));
    REQUIRE(t[1 * plane + 0] == Approx(0.0f));
    REQUIRE(t[2 * plane + 0] == Approx(0.0f));
    REQUIRE(t[0 * plane + plane - 1] == Approx(1.0f));

    // Solid mid-gray (r=128,g=64,b=32) -> exact /255 per plane, not raw 0-255 (the RKNN trap).
    RGBImage mix(64, 48);
    for (int i = 0; i < 64 * 48; ++i) {
        mix.data[size_t(i) * 3 + 0] = 128;
        mix.data[size_t(i) * 3 + 1] = 64;
        mix.data[size_t(i) * 3 + 2] = 32;
    }
    const std::vector<float> tm = yolo_preprocess(mix);
    REQUIRE(tm.size() == plane * 3);
    REQUIRE(tm[0 * plane + plane / 2] == Approx(128.0f / 255.0f));
    REQUIRE(tm[1 * plane + plane / 2] == Approx(64.0f / 255.0f));
    REQUIRE(tm[2 * plane + plane / 2] == Approx(32.0f / 255.0f));
    float maxv = 0.0f;
    for (float v : tm)
        maxv = std::max(maxv, v);
    REQUIRE(maxv <= 1.0f);

    // Non-square input (1280x960) is plainly resized to 640x640 (no letterbox): gradient preserved.
    RGBImage grad(1280, 960);
    for (int y = 0; y < 960; ++y)
        for (int x = 0; x < 1280; ++x) {
            uint8_t* p = grad.pixel(x, y);
            p[0] = uint8_t(x / 5); // 0..255 across width
            p[1] = uint8_t(y / 4); // 0..240 across height
            p[2] = 7;
        }
    const std::vector<float> tg = yolo_preprocess(grad);
    REQUIRE(tg.size() == plane * 3);
    // Left edge is ~0, right edge ~1, top ~0, bottom ~0.94 (plain stretch, no bars).
    REQUIRE(tg[0 * plane + 0] == Approx(0.0f).margin(0.01f));
    REQUIRE(tg[0 * plane + (kYoloInputSize - 1)] == Approx(255.0f / 255.0f).margin(0.01f));
    REQUIRE(tg[1 * plane + 0 * kYoloInputSize + 0] == Approx(0.0f).margin(0.01f));                     // top-left G
    REQUIRE(tg[1 * plane + (kYoloInputSize - 1) * kYoloInputSize + 0] == Approx(240.0f / 255.0f).margin(0.01f)); // bottom-left G
    REQUIRE(tg[2 * plane + plane / 2] == Approx(7.0f / 255.0f));

    REQUIRE(yolo_preprocess(RGBImage()).empty());
}

TEST_CASE("YoloDetector: postprocess matches recorded fixture at conf 0.30 and 0.45", "[ai][yolo]")
{
    const std::vector<float> tensor = load_tensor();
    const auto blocks = load_expected();
    REQUIRE(blocks.size() == 2);

    // conf 0.30 (Pi deploy value)
    const auto d30 = yolo_postprocess(tensor, kYoloOutputChannels, kYoloNumAnchors, 0.30f);
    require_same_detections(d30, blocks[0]);
    REQUIRE(d30.size() == 10); // top-10 truncation (12 anchors above threshold)
    REQUIRE(d30[0].cls == 0);
    REQUIRE(d30[0].conf == Approx(0.94f).margin(1e-5));
    REQUIRE(d30[1].cls == 1);
    REQUIRE(d30[1].conf == Approx(0.825f).margin(1e-5));
    // tie cls0/cls2 at 0.60 -> numpy argmax picks the first class (0)
    REQUIRE(d30[2].cls == 0);
    REQUIRE(d30[2].conf == Approx(0.60f).margin(1e-5));
    // zits class present in top-10
    bool has_zits = false;
    for (const auto& d : d30)
        has_zits = has_zits || d.cls == 2;
    REQUIRE(has_zits);
    // descending confidence
    for (size_t i = 1; i < d30.size(); ++i)
        REQUIRE(d30[i - 1].conf >= d30[i].conf);
    // exactly-0.30 anchor is excluded (strict >)
    REQUIRE(std::none_of(d30.begin(), d30.end(), [](const YoloDetection& d) { return d.conf <= 0.30f; }));

    // conf 0.45: the 0.45 anchor is excluded (strict >), leaving 4.
    const auto d45 = yolo_postprocess(tensor, kYoloOutputChannels, kYoloNumAnchors, 0.45f);
    require_same_detections(d45, blocks[1]);
    REQUIRE(d45.size() == 4);
}

TEST_CASE("YoloDetector: postprocess synthetic edge cases", "[ai][yolo]")
{
    // nc=1 channel (5 rows), 3 anchors: top-10 cap, no NMS (overlapping boxes all kept).
    {
        std::vector<float> t(5 * 3, 0.0f);
        // anchor 0: conf 0.9
        t[4 * 3 + 0] = 0.9f; t[0 * 3 + 0] = 0.f; t[1 * 3 + 0] = 0.f; t[2 * 3 + 0] = 10.f; t[3 * 3 + 0] = 10.f;
        // anchor 1: conf 0.5
        t[4 * 3 + 1] = 0.5f;
        // anchor 2: conf 0.9 (same box, no NMS dedup expected)
        t[4 * 3 + 2] = 0.9f;
        const auto d = yolo_postprocess(t, 5, 3, 0.3f);
        REQUIRE(d.size() == 3);
        REQUIRE(d[0].conf == Approx(0.9f));
        REQUIRE(d[1].conf == Approx(0.9f));
        REQUIRE(d[2].conf == Approx(0.5f));
        REQUIRE(d[0].cls == 0);
        REQUIRE(d[0].box[2] == Approx(10.f));
    }
    // Invalid shapes / empty.
    {
        const std::vector<float> t(4 * 10, 0.0f); // channels < 5 -> no class scores
        REQUIRE(yolo_postprocess(t, 4, 10, 0.3f).empty());
        REQUIRE(yolo_postprocess(nullptr, 7, 8400, 0.3f).empty());
        REQUIRE(yolo_postprocess(std::vector<float>(10, 0.0f), 7, 8400, 0.3f).empty()); // size mismatch
        REQUIRE(yolo_postprocess(std::vector<float>(7 * 8400, 0.0f), 7, 8400, 0.3f).empty()); // all zero
    }
    // Strict threshold: conf == thresh is rejected.
    {
        std::vector<float> t(5 * 2, 0.0f);
        t[4 * 2 + 0] = 0.3f;
        t[4 * 2 + 1] = 0.300001f;
        const auto d = yolo_postprocess(t, 5, 2, 0.3f);
        REQUIRE(d.size() == 1);
        REQUIRE(d[0].conf == Approx(0.300001f));
    }
}
