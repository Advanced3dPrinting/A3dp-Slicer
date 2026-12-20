///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "YoloSession.hpp"
#include "Sha256.hpp"

#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "../../nlohmann/json.hpp"

namespace Slic3r { namespace ai {

namespace {

std::basic_string<ORTCHAR_T> ort_path_from_utf8(const std::string& path)
{
#if defined(_WIN32)
    if (path.empty())
        return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, path.c_str(), int(path.size()), nullptr, 0);
    if (n <= 0)
        throw std::runtime_error("YoloSession: model path is not valid UTF-8");
    std::wstring w(size_t(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, path.c_str(), int(path.size()), w.data(), n);
    return w;
#else
    return path;
#endif
}

bool file_size_bytes(const std::string& path, uint64_t& out_size)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f)
        return false;
    const std::streamoff sz = f.tellg();
    if (sz < 0)
        return false;
    out_size = uint64_t(sz);
    return true;
}

std::string to_lower_ascii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
    return s;
}

bool is_sha256_hex(const std::string& s)
{
    if (s.size() != 64)
        return false;
    for (char ch : s)
        if (!std::isxdigit(static_cast<unsigned char>(ch)))
            return false;
    return true;
}

constexpr uint64_t kMinModelBytes = uint64_t(1024) * 1024; // design §2.7: size > 1 MB

} // namespace

bool parse_yolo_manifest_file(const std::string& path, YoloModelManifest& out, std::string& err)
{
    out = YoloModelManifest{};
    err.clear();

    std::ifstream f(path);
    if (!f) {
        err = "manifest not readable: " + path;
        return false;
    }
    nlohmann::json j;
    try {
        f >> j;
    } catch (const std::exception& e) {
        err = std::string("manifest parse error: ") + e.what();
        return false;
    }
    try {
        if (!j.is_object())
            throw std::runtime_error("manifest root is not an object");
        out.model  = j.at("model").get<std::string>();
        out.sha256 = to_lower_ascii(j.at("sha256").get<std::string>());
        out.classes = j.at("classes").get<std::vector<std::string>>();
        out.source = j.value("source", std::string());
        out.imgsz  = j.value("imgsz", kYoloInputSize);
        out.num_classes = int(out.classes.size());
        out.conf_threshold = j.value("conf_threshold", 0.30f);
        out.bytes = j.value("bytes", uint64_t(0));
    } catch (const std::exception& e) {
        err = std::string("manifest missing/invalid field: ") + e.what();
        return false;
    }
    if (!is_sha256_hex(out.sha256)) {
        err = "manifest sha256 is not 64 hex characters";
        return false;
    }
    if (out.classes.empty()) {
        err = "manifest classes list is empty";
        return false;
    }
    if (out.imgsz != kYoloInputSize) {
        err = "manifest imgsz " + std::to_string(out.imgsz) + " is not the 640 input this core implements";
        return false;
    }
    return true;
}

bool verify_yolo_model_file(const std::string& model_path, const YoloModelManifest& manifest, std::string& err)
{
    err.clear();
    uint64_t size = 0;
    if (!file_size_bytes(model_path, size)) {
        err = "model file missing: " + model_path;
        return false;
    }
    if (size <= kMinModelBytes) {
        err = "model file too small (" + std::to_string(size) + " B): " + model_path;
        return false;
    }
    if (manifest.bytes != 0 && size != manifest.bytes) {
        err = "model size mismatch: manifest " + std::to_string(manifest.bytes) + " B, file " +
              std::to_string(size) + " B";
        return false;
    }
    std::string actual;
    if (!sha256_file_hex(model_path, actual)) {
        err = "cannot read model file for hashing: " + model_path;
        return false;
    }
    const std::string want = to_lower_ascii(manifest.sha256);
    if (actual != want) {
        err = "sha256 mismatch: manifest " + want + ", actual " + actual;
        return false;
    }
    return true;
}

ResolvedFailureModel resolve_failure_model(const std::string& resources_dir, const std::string& datadir)
{
    namespace fs = std::filesystem;
    ResolvedFailureModel out;
    const std::string    model_name    = "failure-yolo11n.onnx";
    const fs::path       models_dir    = fs::path(resources_dir) / "ai" / "models";
    const std::string    manifest_path = (models_dir / "MANIFEST.json").string();

    YoloModelManifest manifest;
    std::string       err;
    if (!parse_yolo_manifest_file(manifest_path, manifest, err)) {
        out.error = "manifest: " + err;
        return out;
    }

    const fs::path override_path = fs::path(datadir) / "ai" / "models" / model_name;
    std::error_code ec;
    if (!datadir.empty() && fs::is_regular_file(override_path, ec) && !ec) {
        if (verify_yolo_model_file(override_path.string(), manifest, err)) {
            out.ok            = true;
            out.path          = override_path.string();
            out.used_override = true;
            return out;
        }
        out.rejection = err;
    }

    const fs::path bundled_path = models_dir / model_name;
    if (verify_yolo_model_file(bundled_path.string(), manifest, err)) {
        out.ok   = true;
        out.path = bundled_path.string();
        return out;
    }
    out.error = err;
    return out;
}

struct YoloSession::Impl {
    Ort::Env             env;
    Ort::SessionOptions  options;
    std::unique_ptr<Ort::Session> session;
    std::string          input_name;
    std::string          output_name;
    std::vector<int64_t> input_shape;
    std::vector<int64_t> output_shape;
    int                  channels = 0;
    int                  anchors  = 0;

    Impl(const std::string& model_path, int intra_op_threads, int inter_op_threads)
        : env(ORT_LOGGING_LEVEL_WARNING, "a3dp_ai_detection")
    {
        options.SetIntraOpNumThreads(intra_op_threads < 1 ? 1 : intra_op_threads);
        options.SetInterOpNumThreads(inter_op_threads < 1 ? 1 : inter_op_threads);
        options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

        try {
            const auto path = ort_path_from_utf8(model_path);
            session = std::make_unique<Ort::Session>(env, path.c_str(), options);
        } catch (const Ort::Exception& e) {
            throw std::runtime_error(std::string("YoloSession: cannot create ORT session for ") + model_path +
                                     ": " + e.what());
        }

        Ort::AllocatorWithDefaultOptions allocator;
        if (session->GetInputCount() != 1 || session->GetOutputCount() < 1)
            throw std::runtime_error("YoloSession: model must expose exactly one input and at least one output");

        {
            auto name = session->GetInputNameAllocated(0, allocator);
            input_name = name.get();
            input_shape = session->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
        }
        {
            auto name = session->GetOutputNameAllocated(0, allocator);
            output_name = name.get();
            output_shape = session->GetOutputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
        }

        // Expect the fleet export contract: input [1,3,640,640] float, output [1,4+nc,anchors].
        if (input_shape.size() != 4 || (input_shape[0] != 1 && input_shape[0] != -1) ||
            input_shape[1] != 3 || input_shape[2] != kYoloInputSize || input_shape[3] != kYoloInputSize) {
            throw std::runtime_error("YoloSession: unexpected input tensor shape (expected [1,3,640,640])");
        }
        if (output_shape.size() != 3 || (output_shape[0] != 1 && output_shape[0] != -1) ||
            output_shape[1] < 5 || output_shape[2] <= 0) {
            throw std::runtime_error("YoloSession: unexpected output tensor shape (expected [1,4+nc,anchors])");
        }
        channels = int(output_shape[1]);
        anchors  = int(output_shape[2]);
    }
};

YoloSession::YoloSession(const std::string& model_path, int intra_op_threads, int inter_op_threads)
    : m_impl(std::make_unique<Impl>(model_path, intra_op_threads, inter_op_threads))
{
}

YoloSession::~YoloSession() = default;
YoloSession::YoloSession(YoloSession&&) noexcept = default;
YoloSession& YoloSession::operator=(YoloSession&&) noexcept = default;

const std::string& YoloSession::input_name() const
{
    if (!m_impl)
        throw std::runtime_error("YoloSession: not initialized");
    return m_impl->input_name;
}

const std::string& YoloSession::output_name() const
{
    if (!m_impl)
        throw std::runtime_error("YoloSession: not initialized");
    return m_impl->output_name;
}

std::vector<float> YoloSession::run(const std::vector<float>& nchw) const
{
    if (!m_impl)
        throw std::runtime_error("YoloSession: not initialized");
    const size_t expected = size_t(3) * size_t(kYoloInputSize) * size_t(kYoloInputSize);
    if (nchw.size() != expected)
        throw std::runtime_error("YoloSession: input must hold 3*640*640 floats");

    const std::array<int64_t, 4> dims{1, 3, kYoloInputSize, kYoloInputSize};
    auto mem_info = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    Ort::Value input = Ort::Value::CreateTensor<float>(
        mem_info, const_cast<float*>(nchw.data()), nchw.size(), dims.data(), dims.size());

    const char* input_names[]  = { m_impl->input_name.c_str() };
    const char* output_names[] = { m_impl->output_name.c_str() };
    Ort::RunOptions run_options;
    std::vector<Ort::Value> outputs;
    try {
        outputs = m_impl->session->Run(run_options, input_names, &input, 1, output_names, 1);
    } catch (const Ort::Exception& e) {
        throw std::runtime_error(std::string("YoloSession: inference failed: ") + e.what());
    }
    if (outputs.size() != 1)
        throw std::runtime_error("YoloSession: expected exactly one output tensor");
    const auto info = outputs[0].GetTensorTypeAndShapeInfo();
    const size_t total = info.GetElementCount();
    const float* data = outputs[0].GetTensorData<float>();
    return std::vector<float>(data, data + total);
}

std::vector<YoloDetection> YoloSession::detect(const RGBImage& frame, float conf_thresh) const
{
    if (!m_impl)
        throw std::runtime_error("YoloSession: not initialized");
    const std::vector<float> input = yolo_preprocess(frame);
    if (input.empty())
        return {};
    const std::vector<float> output = run(input);
    if (output.size() != size_t(m_impl->channels) * size_t(m_impl->anchors))
        return {};
    return yolo_postprocess(output, m_impl->channels, m_impl->anchors, conf_thresh);
}

bool YoloSession::self_test(std::string& err) const
{
    err.clear();
    if (!m_impl) {
        err = "session not initialized";
        return false;
    }
    try {
        const std::vector<float> zeros(size_t(3) * size_t(kYoloInputSize) * size_t(kYoloInputSize), 0.0f);
        const std::vector<float> output = run(zeros);
        if (output.size() != size_t(m_impl->channels) * size_t(m_impl->anchors)) {
            std::ostringstream ss;
            ss << "unexpected dry-run output size " << output.size() << " (expected "
               << size_t(m_impl->channels) * size_t(m_impl->anchors) << ")";
            err = ss.str();
            return false;
        }
        for (float v : output) {
            if (!(v == v) || v > 1e30f || v < -1e30f) {
                err = "dry-run output contains non-finite values";
                return false;
            }
        }
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
    return true;
}

}} // namespace Slic3r::ai
