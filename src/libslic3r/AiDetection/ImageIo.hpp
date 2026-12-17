///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_ImageIo_hpp_
#define slic3r_AiDetection_ImageIo_hpp_

#include "GrayImage.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r { namespace ai {

// JPEG snapshot decode (libjpeg, already linked into libslic3r). Always produces RGB8,
// expanding grayscale JPEGs to RGB. Never throws; corrupt/truncated input returns false.
bool decode_jpeg(const uint8_t* data, size_t size, RGBImage& out);
bool decode_jpeg(const std::vector<uint8_t>& data, RGBImage& out);
bool decode_jpeg_file(const std::string& path, RGBImage& out);

// JPEG encode (tests / local frame archive). One-shot compression to a byte buffer.
bool encode_jpeg(const RGBImage& img, std::vector<uint8_t>& out, int quality = 90);

// Cheap magic check matching a3dp-bedgate-detect.py's fetch_jpeg validation (SOI marker).
bool is_jpeg(const uint8_t* data, size_t size);

// PNG bed reference frame, 8-bit grayscale, through libslic3r's PNGReadWrite helpers.
bool write_png_gray(const std::string& path, const GrayImage& img);
bool read_png_gray(const std::string& path, GrayImage& out);
bool decode_png_gray(const uint8_t* data, size_t size, GrayImage& out);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_ImageIo_hpp_
