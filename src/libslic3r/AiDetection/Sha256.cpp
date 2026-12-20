///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "Sha256.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

namespace Slic3r { namespace ai {

namespace {

const uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

struct Sha256Ctx {
    uint32_t state[8];
    uint64_t total_bytes;
    uint8_t  buf[64];
    size_t   buf_len;
};

void sha256_init(Sha256Ctx& c)
{
    c.state[0] = 0x6a09e667u; c.state[1] = 0xbb67ae85u; c.state[2] = 0x3c6ef372u; c.state[3] = 0xa54ff53au;
    c.state[4] = 0x510e527fu; c.state[5] = 0x9b05688cu; c.state[6] = 0x1f83d9abu; c.state[7] = 0x5be0cd19u;
    c.total_bytes = 0;
    c.buf_len = 0;
}

void sha256_transform(Sha256Ctx& c, const uint8_t* block)
{
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (uint32_t(block[i * 4 + 0]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
               (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c.state[0], b = c.state[1], cc = c.state[2], d = c.state[3];
    uint32_t e = c.state[4], f = c.state[5], g = c.state[6], h = c.state[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t S1    = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const uint32_t ch    = (e & f) ^ (~e & g);
        const uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
        const uint32_t S0    = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const uint32_t maj   = (a & b) ^ (a & cc) ^ (b & cc);
        const uint32_t temp2 = S0 + maj;
        h  = g;
        g  = f;
        f  = e;
        e  = d + temp1;
        d  = cc;
        cc = b;
        b  = a;
        a  = temp1 + temp2;
    }
    c.state[0] += a; c.state[1] += b; c.state[2] += cc; c.state[3] += d;
    c.state[4] += e; c.state[5] += f; c.state[6] += g;  c.state[7] += h;
}

void sha256_update(Sha256Ctx& c, const uint8_t* data, size_t len)
{
    c.total_bytes += len;
    if (c.buf_len > 0) {
        const size_t take = std::min(len, size_t(64) - c.buf_len);
        std::memcpy(c.buf + c.buf_len, data, take);
        c.buf_len += take;
        data      += take;
        len       -= take;
        if (c.buf_len == 64) {
            sha256_transform(c, c.buf);
            c.buf_len = 0;
        }
    }
    while (len >= 64) {
        sha256_transform(c, data);
        data += 64;
        len  -= 64;
    }
    if (len > 0) {
        std::memcpy(c.buf, data, len);
        c.buf_len = len;
    }
}

std::string sha256_final_hex(Sha256Ctx& c)
{
    const uint64_t bit_len = c.total_bytes * 8;
    const uint8_t  one     = 0x80;
    sha256_update(c, &one, 1);
    static const uint8_t zeros[64] = {0};
    if (c.buf_len > 56)
        sha256_update(c, zeros, 64 - c.buf_len + 56);
    sha256_update(c, zeros, 56 - c.buf_len);
    uint8_t len_be[8];
    for (int i = 0; i < 8; ++i)
        len_be[i] = uint8_t((bit_len >> (56 - 8 * i)) & 0xff);
    sha256_update(c, len_be, 8);

    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 8; ++i) {
        for (int s = 28; s >= 0; s -= 4)
            out.push_back(hex[(c.state[i] >> s) & 0xf]);
    }
    return out;
}

} // namespace

std::string sha256_hex(const void* data, size_t len)
{
    Sha256Ctx ctx;
    sha256_init(ctx);
    if (data && len > 0)
        sha256_update(ctx, static_cast<const uint8_t*>(data), len);
    return sha256_final_hex(ctx);
}

bool sha256_file_hex(const std::string& path, std::string& out_hex)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    Sha256Ctx ctx;
    sha256_init(ctx);
    std::vector<char> buf(1 << 16);
    while (f) {
        f.read(buf.data(), std::streamsize(buf.size()));
        const std::streamsize n = f.gcount();
        if (n > 0)
            sha256_update(ctx, reinterpret_cast<const uint8_t*>(buf.data()), size_t(n));
    }
    if (!f.eof())
        return false;
    out_hex = sha256_final_hex(ctx);
    return true;
}

}} // namespace Slic3r::ai
