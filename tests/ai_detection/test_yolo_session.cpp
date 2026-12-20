///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/AiDetection/ImageIo.hpp"
#include "libslic3r/AiDetection/Sha256.hpp"
#include "libslic3r/AiDetection/YoloSession.hpp"

#include "../../src/nlohmann/json.hpp"

#include <cmath>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace Slic3r::ai;

namespace {

std::string model_dir() { return std::string(AI_MODEL_DIR); }
std::string model_path() { return model_dir() + "/failure-yolo11n.onnx"; }
std::string manifest_path() { return model_dir() + "/MANIFEST.json"; }
std::string data_path(const std::string& name) { return std::string(TEST_DATA_DIR) + "/ai/" + name; }

bool file_readable(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    return f.good();
}

// Parity/self-tests run only when the failure model is present (bundled in resources/ai/models).
// Without it the ONNX Runtime session tests skip cleanly (Catch2 v2 has no SKIP; WARN + early
// return keeps the suite green on stripped trees that omit the 10.6 MB model).
bool model_available()
{
    if (file_readable(model_path()) && file_readable(manifest_path()))
        return true;
    WARN("failure model not bundled at " << model_dir() << " — skipping ONNX Runtime session test");
    return false;
}

} // namespace

TEST_CASE("Sha256: FIPS 180-4 test vectors", "[ai][sha256]")
{
    using namespace Slic3r::ai;
    CHECK(sha256_hex("", 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(sha256_hex("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const char* msg = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK(sha256_hex(msg, std::char_traits<char>::length(msg)) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    const std::string million_a(1000000, 'a');
    CHECK(sha256_hex(million_a.data(), million_a.size()) ==
          "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

    std::string out;
    CHECK_FALSE(sha256_file_hex(model_dir() + "/does-not-exist.bin", out));
}

TEST_CASE("YoloSession: bundled manifest verifies the shipped failure model", "[ai][yolo][session]")
{
    if (!model_available())
        return;

    YoloModelManifest manifest;
    std::string err;
    REQUIRE(parse_yolo_manifest_file(manifest_path(), manifest, err));
    CHECK(err.empty());
    CHECK(manifest.model == "failure-yolo11n");
    CHECK(manifest.sha256 == "9f67ec30f2b9050740fca3182986e3f60dab721ca509911b49c31acd0eeaaa96");
    CHECK(manifest.imgsz == kYoloInputSize);
    CHECK(manifest.classes == std::vector<std::string>{"spaghetti", "stringing", "zits"});
    CHECK(manifest.num_classes == kYoloNumClasses);
    CHECK(manifest.conf_threshold == Approx(0.30f));
    CHECK(manifest.bytes == uint64_t(10606132));

    std::string verr;
    REQUIRE(verify_yolo_model_file(model_path(), manifest, verr));
    CHECK(verr.empty());

    // A tampered manifest hash must be rejected, not silently accepted.
    YoloModelManifest bad = manifest;
    bad.sha256 = std::string(64, '0');
    std::string bad_err;
    CHECK_FALSE(verify_yolo_model_file(model_path(), bad, bad_err));
    CHECK(bad_err.find("sha256 mismatch") != std::string::npos);

    // Declared byte count must match exactly when present in the manifest.
    bad = manifest;
    bad.bytes = manifest.bytes + 1;
    CHECK_FALSE(verify_yolo_model_file(model_path(), bad, bad_err));
    CHECK(bad_err.find("size mismatch") != std::string::npos);

    CHECK_FALSE(verify_yolo_model_file(model_dir() + "/does-not-exist.onnx", manifest, bad_err));
}

TEST_CASE("YoloSession: ORT session loads the bundled model and passes the dry-run self-test", "[ai][yolo][session]")
{
    if (!model_available())
        return;

    std::unique_ptr<YoloSession> sess;
    REQUIRE_NOTHROW(sess = std::make_unique<YoloSession>(model_path()));
    REQUIRE(sess != nullptr);
    CHECK(sess->input_name() == "images");
    CHECK(sess->output_name() == "output0");

    std::string err;
    CHECK(sess->self_test(err));
    CHECK(err.empty());

    // A missing/corrupt model throws std::runtime_error instead of crashing (design §2.7).
    CHECK_THROWS_AS(YoloSession(model_dir() + "/does-not-exist.onnx"), std::runtime_error);
}

TEST_CASE("YoloSession: detections match the recorded Python reference", "[ai][yolo][session]")
{
    if (!model_available())
        return;

    std::ifstream jf(data_path("yolo_parity_expected.json"));
    REQUIRE(jf.good());
    nlohmann::json expected;
    jf >> expected;

    const float conf_thresh = expected.at("conf_threshold").get<float>();
    REQUIRE(conf_thresh == Approx(0.30f));

    std::string sha;
    REQUIRE(sha256_file_hex(model_path(), sha));
    REQUIRE(sha == expected.at("model_sha256").get<std::string>());

    std::unique_ptr<YoloSession> sess;
    REQUIRE_NOTHROW(sess = std::make_unique<YoloSession>(model_path()));
    REQUIRE(sess != nullptr);

    // Reference recorded by tests/ai_detection/gen_parity_reference.py with onnxruntime 1.31.1.
    // Design §2.9 tolerance: class exact, confidence within ±0.02; raw box values follow the
    // same resize/float path so allow a small margin for rounding differences.
    constexpr float kConfTol = 0.02f;
    constexpr float kBoxTol  = 2.0f;

    int frames_checked = 0;
    for (const auto& item : expected.at("frames").items()) {
        const std::string& name = item.key();
        INFO("frame " << name);

        RGBImage frame;
        REQUIRE(decode_jpeg_file(data_path(name), frame));

        const std::vector<YoloDetection> got = sess->detect(frame, conf_thresh);
        const auto& want = item.value().at("detections");
        INFO("got " << got.size() << " detections, expected " << want.size());
        REQUIRE(got.size() == want.size());

        for (size_t i = 0; i < got.size(); ++i) {
            INFO("detection " << i);
            CHECK(got[i].cls == want[i].at("cls").get<int>());
            CHECK(got[i].conf == Approx(want[i].at("conf").get<float>()).margin(kConfTol));
            const auto& box = want[i].at("box");
            for (int k = 0; k < 4; ++k)
                CHECK(got[i].box[k] == Approx(box[k].get<float>()).margin(kBoxTol));
        }
        ++frames_checked;
    }
    CHECK(frames_checked == 3);
}
