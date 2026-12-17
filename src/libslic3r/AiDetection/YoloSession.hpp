///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_YoloSession_hpp_
#define slic3r_AiDetection_YoloSession_hpp_

#include "YoloDetector.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r { namespace ai {

// Metadata of resources/ai/models/MANIFEST.json (design §2.7). The manifest travels with the
// bundled failure model so a user-supplied override under <datadir>/ai/models can be verified
// against the same hash before it is loaded.
struct YoloModelManifest {
    std::string model;            // "failure-yolo11n"
    std::string sha256;           // lowercase hex sha256 of the .onnx file
    std::string source;           // provenance note (optional)
    int         imgsz        = kYoloInputSize;
    int         num_classes  = kYoloNumClasses;
    std::vector<std::string> classes;
    float       conf_threshold = 0.30f;
    uint64_t    bytes        = 0; // 0 = not declared in the manifest
};

// Parses MANIFEST.json. Returns false with a reason in err on I/O/parse/shape errors.
bool parse_yolo_manifest_file(const std::string& path, YoloModelManifest& out, std::string& err);

// Model-file verification per design §2.7: file exists, size > 1 MB, sha256 matches the manifest
// (and the exact byte count when the manifest declares one). Returns false + reason otherwise.
bool verify_yolo_model_file(const std::string& model_path, const YoloModelManifest& manifest, std::string& err);

// Failure-model resolution per design §2.7: the user override
// <datadir>/ai/models/failure-yolo11n.onnx is searched first and verified against the bundled
// <resources>/ai/models/MANIFEST.json; a hash/size mismatch is rejected (reason recorded in
// `rejection`) and the bundled <resources>/ai/models/failure-yolo11n.onnx is used instead when it
// verifies. ok=false + `error` when neither file verifies (the caller degrades, never crashes).
struct ResolvedFailureModel {
    bool        ok            = false;
    std::string path;
    bool        used_override = false;
    std::string rejection; // non-empty when a user override existed but failed verification
    std::string error;     // reason when !ok
};
ResolvedFailureModel resolve_failure_model(const std::string& resources_dir, const std::string& datadir);

// ONNX Runtime CPU session around the YOLO11n failure detector (design §2.1: one Ort::Env +
// Ort::Session per instance, CPU EP only, intra_op=1 / inter_op=1, ORT_ENABLE_ALL graph
// optimization; the model's only provider is the default CPU EP). Pimpl keeps the ORT headers
// out of libslic3r's public headers.
//
// Construction throws std::runtime_error on any failure (missing/corrupt file, ORT error,
// unexpected input/output tensor layout); callers wrap it in try/catch and degrade (design §2.7).
class YoloSession {
public:
    explicit YoloSession(const std::string& model_path, int intra_op_threads = 1, int inter_op_threads = 1);
    ~YoloSession();
    YoloSession(YoloSession&&) noexcept;
    YoloSession& operator=(YoloSession&&) noexcept;
    YoloSession(const YoloSession&)            = delete;
    YoloSession& operator=(const YoloSession&) = delete;

    const std::string& input_name() const;
    const std::string& output_name() const;

    // Raw invocation: input is planar NCHW float32 (3 * 640 * 640); returns output tensor flattened
    // channel-major [channels * anchors] (the model's output0 is [1, 7, 8400]).
    std::vector<float> run(const std::vector<float>& nchw) const;

    // Full pipeline: yolo_preprocess (640x640 RGB /255 NCHW) -> ORT -> yolo_postprocess
    // (argmax per anchor, strict conf > conf_thresh, top-10, no NMS). Empty on bad input.
    std::vector<YoloDetection> detect(const RGBImage& frame, float conf_thresh = 0.30f) const;

    // Dry 1x3x640x640 zero-input run (design §2.7 load verification). Returns false + reason
    // when inference fails or the output tensor size does not match the model's [channels, anchors].
    bool self_test(std::string& err) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_YoloSession_hpp_
