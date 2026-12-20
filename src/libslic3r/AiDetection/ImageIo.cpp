///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "ImageIo.hpp"
#include "PNGReadWrite.hpp"

#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>

#include <jpeglib.h>

namespace Slic3r { namespace ai {

namespace {

struct JpegErrorMgr {
    jpeg_error_mgr pub;
    jmp_buf        setjmp_buffer;
    char           message[JMSG_LENGTH_MAX];
    void*          scratch; // buffer to free when longjmp fires mid-call
};

METHODDEF(void) jpeg_error_exit(j_common_ptr cinfo)
{
    auto* err = reinterpret_cast<JpegErrorMgr*>(cinfo->err);
    (*cinfo->err->format_message)(cinfo, err->message);
    std::longjmp(err->setjmp_buffer, 1);
}

METHODDEF(void) jpeg_output_message(j_common_ptr cinfo)
{
    // Silence stderr chatter from libjpeg (warnings on truncated snapshots etc.).
    char buf[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, buf);
    (void)buf;
}

} // namespace

bool is_jpeg(const uint8_t* data, size_t size)
{
    return data != nullptr && size >= 2 && data[0] == 0xFF && data[1] == 0xD8;
}

bool decode_jpeg(const uint8_t* data, size_t size, RGBImage& out)
{
    out = RGBImage();
    if (!is_jpeg(data, size) || size < 4)
        return false;

    jpeg_decompress_struct cinfo;
    JpegErrorMgr            jerr;
    std::memset(&cinfo, 0, sizeof(cinfo));
    std::memset(&jerr, 0, sizeof(jerr));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit    = jpeg_error_exit;
    jerr.pub.output_message = jpeg_output_message;
    jerr.scratch = nullptr;

    if (setjmp(jerr.setjmp_buffer)) {
        if (jerr.scratch)
            std::free(jerr.scratch);
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, const_cast<unsigned char*>(data), static_cast<unsigned long>(size));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    const int w = int(cinfo.output_width);
    const int h = int(cinfo.output_height);
    // Guard against absurd dimensions from malformed headers before allocating.
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || size_t(w) * size_t(h) > (size_t(1) << 27)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    const size_t row_bytes = size_t(w) * 3;
    uint8_t* buf = static_cast<uint8_t*>(std::malloc(row_bytes * size_t(h)));
    if (!buf) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    jerr.scratch = buf;

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row[1] = { buf + row_bytes * size_t(cinfo.output_scanline) };
        jpeg_read_scanlines(&cinfo, row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    out.width  = w;
    out.height = h;
    out.data.assign(buf, buf + row_bytes * size_t(h));
    std::free(buf);
    jerr.scratch = nullptr;
    return true;
}

bool decode_jpeg(const std::vector<uint8_t>& data, RGBImage& out)
{
    return decode_jpeg(data.data(), data.size(), out);
}

bool decode_jpeg_file(const std::string& path, RGBImage& out)
{
    out = RGBImage();
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (bytes.empty())
        return false;
    return decode_jpeg(bytes.data(), bytes.size(), out);
}

bool encode_jpeg(const RGBImage& img, std::vector<uint8_t>& out, int quality)
{
    out.clear();
    if (img.empty() || quality < 1 || quality > 100)
        return false;

    jpeg_compress_struct cinfo;
    JpegErrorMgr         jerr;
    std::memset(&cinfo, 0, sizeof(cinfo));
    std::memset(&jerr, 0, sizeof(jerr));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit     = jpeg_error_exit;
    jerr.pub.output_message = jpeg_output_message;
    jerr.scratch = nullptr;

    if (setjmp(jerr.setjmp_buffer)) {
        if (jerr.scratch)
            std::free(jerr.scratch);
        jpeg_destroy_compress(&cinfo);
        return false;
    }

    jpeg_create_compress(&cinfo);
    unsigned char* mem = nullptr;
    unsigned long  mem_size = 0;
    jpeg_mem_dest(&cinfo, &mem, &mem_size);
    jerr.scratch = mem;

    cinfo.image_width      = JDIMENSION(img.width);
    cinfo.image_height     = JDIMENSION(img.height);
    cinfo.input_components = 3;
    cinfo.in_color_space   = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    const size_t row_bytes = size_t(img.width) * 3;
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row[1] = { const_cast<JSAMPROW>(img.data.data() + row_bytes * size_t(cinfo.next_scanline)) };
        jpeg_write_scanlines(&cinfo, row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    out.assign(mem, mem + mem_size);
    std::free(mem);
    jerr.scratch = nullptr;
    return !out.empty();
}

bool write_png_gray(const std::string& path, const GrayImage& img)
{
    if (img.empty())
        return false;
    return png::write_gray_to_file(path, size_t(img.width), size_t(img.height), img.data);
}

bool decode_png_gray(const uint8_t* data, size_t size, GrayImage& out)
{
    out = GrayImage();
    if (!data || size < 8)
        return false;
    png::ImageGreyscale img;
    if (!png::decode_png(png::ReadBuf{data, size}, img))
        return false;
    if (img.cols == 0 || img.rows == 0 || img.buf.size() != img.cols * img.rows)
        return false;
    out.width  = int(img.cols);
    out.height = int(img.rows);
    out.data   = std::move(img.buf);
    return true;
}

bool read_png_gray(const std::string& path, GrayImage& out)
{
    out = GrayImage();
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (bytes.empty())
        return false;
    return decode_png_gray(bytes.data(), bytes.size(), out);
}

}} // namespace Slic3r::ai
