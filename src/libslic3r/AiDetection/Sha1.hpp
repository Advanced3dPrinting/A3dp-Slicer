///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_Sha1_hpp_
#define slic3r_AiDetection_Sha1_hpp_

#include <cstddef>
#include <string>

namespace Slic3r { namespace ai {

// Self-contained SHA-1 (FIPS 180-4) returning a lowercase hex digest. Used only for the
// per-printer bed-reference file name: <datadir>/ai/bed_ref/<sha1(print_host)[:12]>.png
// (design §2.2/§2.7). Not used for anything security-sensitive.
std::string sha1_hex(const void* data, size_t len);
std::string sha1_hex(const std::string& text);

// First 12 hex characters of sha1(print_host): the bed-reference file stem.
std::string bed_ref_key(const std::string& print_host);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_Sha1_hpp_
