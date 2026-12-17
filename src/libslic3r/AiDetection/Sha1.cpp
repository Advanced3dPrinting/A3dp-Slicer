///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "Sha1.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace Slic3r { namespace ai {

namespace {

inline uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

struct Sha1Ctx {
    uint32_t state[5];
    uint64_t total_bytes;
    uint8_t  buf[64];
    size_t   buf_len;
};

void sha1_init(Sha1Ctx& c)
{
    c.state[0] = 0x67452301u;
    c.state[1] = 0xefcdab89u;
    c.state[2] = 0x98badcfeu;
    c.state[3] = 0x10325476u;
    c.state[4] = 0xc3d2e1f0u;
    c.total_bytes = 0;
    c.buf_len = 0;
}

void sha1_block(Sha1Ctx& c, const uint8_t* block)
{
    uint32_t w[80];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
               (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
    for (int i = 16; i < 80; ++i)
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    uint32_t a = c.state[0], b = c.state[1], d = c.state[2], e = c.state[3], f = c.state[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t k, t;
        if (i < 20) {
            k = 0x5a827999u;
            t = (b & d) | ((~b) & e);
        } else if (i < 40) {
            k = 0x6ed9eba1u;
            t = b ^ d ^ e;
        } else if (i < 60) {
            k = 0x8f1bbcdcu;
            t = (b & d) | (b & e) | (d & e);
        } else {
            k = 0xca62c1d6u;
            t = b ^ d ^ e;
        }
        const uint32_t tmp = rol32(a, 5) + t + f + k + w[i];
        f = e;
        e = d;
        d = rol32(b, 30);
        b = a;
        a = tmp;
    }
    c.state[0] += a;
    c.state[1] += b;
    c.state[2] += d;
    c.state[3] += e;
    c.state[4] += f;
}

void sha1_update(Sha1Ctx& c, const uint8_t* data, size_t len)
{
    c.total_bytes += len;
    while (len > 0) {
        const size_t take = std::min(len, size_t(64) - c.buf_len);
        std::memcpy(c.buf + c.buf_len, data, take);
        c.buf_len += take;
        data += take;
        len -= take;
        if (c.buf_len == 64) {
            sha1_block(c, c.buf);
            c.buf_len = 0;
        }
    }
}

void sha1_final(Sha1Ctx& c, uint8_t out[20])
{
    const uint64_t bit_len = c.total_bytes * 8u;
    const uint8_t  pad = 0x80;
    sha1_update(c, &pad, 1);
    const uint8_t zero = 0;
    while (c.buf_len != 56)
        sha1_update(c, &zero, 1);
    uint8_t len_be[8];
    for (int i = 0; i < 8; ++i)
        len_be[i] = uint8_t(bit_len >> (56 - 8 * i));
    // sha1_update would bump total_bytes, but the length words are fed to the block directly.
    std::memcpy(c.buf + 56, len_be, 8);
    sha1_block(c, c.buf);
    for (int i = 0; i < 5; ++i) {
        out[i * 4]     = uint8_t(c.state[i] >> 24);
        out[i * 4 + 1] = uint8_t(c.state[i] >> 16);
        out[i * 4 + 2] = uint8_t(c.state[i] >> 8);
        out[i * 4 + 3] = uint8_t(c.state[i]);
    }
}

} // namespace

std::string sha1_hex(const void* data, size_t len)
{
    Sha1Ctx c;
    sha1_init(c);
    if (len > 0)
        sha1_update(c, static_cast<const uint8_t*>(data), len);
    uint8_t digest[20];
    sha1_final(c, digest);
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(40);
    for (uint8_t b : digest) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0x0f]);
    }
    return out;
}

std::string sha1_hex(const std::string& text)
{
    return sha1_hex(text.data(), text.size());
}

std::string bed_ref_key(const std::string& print_host)
{
    return sha1_hex(print_host).substr(0, 12);
}

}} // namespace Slic3r::ai
