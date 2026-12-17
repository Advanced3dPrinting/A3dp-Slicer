///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_Sha256_hpp_
#define slic3r_AiDetection_Sha256_hpp_

#include <cstddef>
#include <cstdint>
#include <string>

namespace Slic3r { namespace ai {

// Self-contained SHA-256 (FIPS 180-4) used to verify the bundled/override ONNX failure model
// against resources/ai/models/MANIFEST.json (design §2.7). No external crypto dependency.
std::string sha256_hex(const void* data, size_t len);

// Hashes a file in 64 KiB chunks. Returns false (and leaves out_hex untouched) on I/O error.
bool sha256_file_hex(const std::string& path, std::string& out_hex);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_Sha256_hpp_
