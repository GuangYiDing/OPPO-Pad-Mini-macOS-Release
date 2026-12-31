// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Zero-dependency Cryptographic Vault, PIN/Pattern Normalization,
// and Persistent Anti-Bruteforce Lockout Core.
//
// Shared header compiled identically by:
//   - tests/unlock_host_test.cpp (Gate C Mac host ASan+UBSan unit tests)
//   - tools/tablet/OPDUnlock/opd-unlockd.mm (root helper daemon)
//   - tools/tablet/OPDUnlock/opd-unlock-ctl.mm (CLI management tool)
//   - tools/tablet/OPDUnlock/Plugin/OPDUnlockMechanism.mm (SecurityAgent plugin)

#pragma once

#ifndef __STDC_WANT_LIB_EXT1__
#define __STDC_WANT_LIB_EXT1__ 1
#endif
#include <string.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>

#if defined(__APPLE__)
extern "C" int memset_s(void *s, size_t smax, int c, size_t n);
#endif

namespace opd_unlock {

// -----------------------------------------------------------------------------
// Constants
// -----------------------------------------------------------------------------
constexpr uint32_t kVaultVersion           = 1u;
constexpr uint32_t kDefaultPbkdf2Iters     = 150000u;
constexpr uint32_t kMinPbkdf2Iters         = 10000u;
constexpr size_t   kSaltLen                = 16u;
constexpr size_t   kIvLen                  = 12u;
constexpr size_t   kTagLen                 = 16u;
constexpr size_t   kKeyLen                 = 32u;

constexpr size_t   kMinPinLen              = 4u;
constexpr size_t   kMaxPinLen              = 8u;
constexpr size_t   kMinPatternNodes        = 4u;
constexpr size_t   kMaxPatternNodes        = 9u;

constexpr uint32_t kLockoutTier1Fails      = 5u;
constexpr uint32_t kLockoutTier1Sec        = 30u;
constexpr uint32_t kLockoutTier2Fails      = 8u;
constexpr uint32_t kLockoutTier2Sec        = 300u;
constexpr uint32_t kLockoutForceNativeFails = 10u;

// -----------------------------------------------------------------------------
// Secure memory wiping & constant-time comparison
// -----------------------------------------------------------------------------
inline void secureZero(void *ptr, size_t len) {
    if (!ptr || len == 0) return;
#if defined(__APPLE__) || defined(__STDC_LIB_EXT1__)
    (void)memset_s(ptr, len, 0, len);
#else
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    while (len--) *p++ = 0u;
#endif
}

inline void secureZeroString(std::string &s) {
    if (!s.empty()) {
        secureZero(&s[0], s.size());
        s.clear();
    }
}

inline bool constantTimeEqual(const uint8_t *a, const uint8_t *b, size_t len) {
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0u;
}

// -----------------------------------------------------------------------------
// SHA-256 (FIPS 180-4)
// -----------------------------------------------------------------------------
namespace detail {

inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

inline uint32_t loadBe32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           (static_cast<uint32_t>(p[3]));
}

inline void storeBe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 8)  & 0xffu);
    p[3] = static_cast<uint8_t>(v & 0xffu);
}

inline void storeBe64(uint8_t *p, uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<uint8_t>(v & 0xffu);
        v >>= 8;
    }
}

struct Sha256Ctx {
    uint32_t h[8];
    uint8_t  buf[64];
    size_t   bufLen;
    uint64_t totalBits;
};

inline void sha256Init(Sha256Ctx &c) {
    c.h[0] = 0x6a09e667u; c.h[1] = 0xbb67ae85u;
    c.h[2] = 0x3c6ef372u; c.h[3] = 0xa54ff53au;
    c.h[4] = 0x510e527fu; c.h[5] = 0x9b05688cu;
    c.h[6] = 0x1f83d9abu; c.h[7] = 0x5be0cd19u;
    c.bufLen = 0;
    c.totalBits = 0;
}

inline void sha256Compress(Sha256Ctx &c, const uint8_t block[64]) {
    static constexpr uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = loadBe32(block + i * 4);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c.h[0], b = c.h[1], cc = c.h[2], d = c.h[3];
    uint32_t e = c.h[4], f = c.h[5], g = c.h[6], hh = c.h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c.h[0] += a; c.h[1] += b; c.h[2] += cc; c.h[3] += d;
    c.h[4] += e; c.h[5] += f; c.h[6] += g;  c.h[7] += hh;
    secureZero(w, sizeof(w));
}

inline void sha256Update(Sha256Ctx &c, const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    c.totalBits += static_cast<uint64_t>(len) * 8ULL;
    size_t off = 0;
    if (c.bufLen > 0) {
        size_t take = std::min(64u - c.bufLen, len);
        std::memcpy(c.buf + c.bufLen, data, take);
        c.bufLen += take;
        off += take;
        if (c.bufLen == 64) {
            sha256Compress(c, c.buf);
            c.bufLen = 0;
        }
    }
    while (off + 64 <= len) {
        sha256Compress(c, data + off);
        off += 64;
    }
    if (off < len) {
        c.bufLen = len - off;
        std::memcpy(c.buf, data + off, c.bufLen);
    }
}

inline void sha256Final(Sha256Ctx &c, uint8_t out[32]) {
    c.buf[c.bufLen++] = 0x80u;
    if (c.bufLen > 56) {
        std::memset(c.buf + c.bufLen, 0, 64 - c.bufLen);
        sha256Compress(c, c.buf);
        c.bufLen = 0;
    }
    std::memset(c.buf + c.bufLen, 0, 56 - c.bufLen);
    storeBe64(c.buf + 56, c.totalBits);
    sha256Compress(c, c.buf);
    for (int i = 0; i < 8; ++i) storeBe32(out + i * 4, c.h[i]);
    secureZero(&c, sizeof(c));
}

} // namespace detail

inline void sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    detail::Sha256Ctx c;
    detail::sha256Init(c);
    detail::sha256Update(c, data, len);
    detail::sha256Final(c, out);
}

inline void hmacSha256(const uint8_t *key, size_t keyLen,
                       const uint8_t *msg, size_t msgLen,
                       uint8_t out[32]) {
    uint8_t kPad[64];
    std::memset(kPad, 0, sizeof(kPad));
    if (keyLen > 64) {
        sha256(key, keyLen, kPad);
    } else if (keyLen > 0) {
        std::memcpy(kPad, key, keyLen);
    }
    uint8_t iPad[64], oPad[64];
    for (size_t i = 0; i < 64; ++i) {
        iPad[i] = static_cast<uint8_t>(kPad[i] ^ 0x36u);
        oPad[i] = static_cast<uint8_t>(kPad[i] ^ 0x5cu);
    }
    uint8_t innerHash[32];
    detail::Sha256Ctx ci;
    detail::sha256Init(ci);
    detail::sha256Update(ci, iPad, 64);
    detail::sha256Update(ci, msg, msgLen);
    detail::sha256Final(ci, innerHash);

    detail::Sha256Ctx co;
    detail::sha256Init(co);
    detail::sha256Update(co, oPad, 64);
    detail::sha256Update(co, innerHash, 32);
    detail::sha256Final(co, out);

    secureZero(kPad, sizeof(kPad));
    secureZero(iPad, sizeof(iPad));
    secureZero(oPad, sizeof(oPad));
    secureZero(innerHash, sizeof(innerHash));
}

// PBKDF2-HMAC-SHA256 (RFC 2898 / RFC 6070), pre-hashed inner/outer pad optimization
inline void pbkdf2HmacSha256(const uint8_t *password, size_t passLen,
                             const uint8_t *salt, size_t saltLen,
                             uint32_t iterations,
                             uint8_t *outKey, size_t outLen) {
    if (iterations == 0 || outLen == 0) return;

    uint8_t kPad[64];
    std::memset(kPad, 0, sizeof(kPad));
    if (passLen > 64) {
        sha256(password, passLen, kPad);
    } else if (passLen > 0) {
        std::memcpy(kPad, password, passLen);
    }
    uint8_t iPad[64], oPad[64];
    for (size_t i = 0; i < 64; ++i) {
        iPad[i] = static_cast<uint8_t>(kPad[i] ^ 0x36u);
        oPad[i] = static_cast<uint8_t>(kPad[i] ^ 0x5cu);
    }
    // Precompute SHA256 state after 64-byte iPad / oPad blocks for 2x speedup
    detail::Sha256Ctx baseInner, baseOuter;
    detail::sha256Init(baseInner);
    detail::sha256Update(baseInner, iPad, 64);
    detail::sha256Init(baseOuter);
    detail::sha256Update(baseOuter, oPad, 64);

    auto fastHmac = [&](const uint8_t *m, size_t mLen, uint8_t dst[32]) {
        uint8_t tmp[32];
        detail::Sha256Ctx ci = baseInner;
        detail::sha256Update(ci, m, mLen);
        detail::sha256Final(ci, tmp);
        detail::Sha256Ctx co = baseOuter;
        detail::sha256Update(co, tmp, 32);
        detail::sha256Final(co, dst);
        secureZero(tmp, sizeof(tmp));
    };

    uint32_t blockIndex = 1u;
    size_t produced = 0;
    std::vector<uint8_t> saltBlock(saltLen + 4u);
    if (saltLen > 0) std::memcpy(saltBlock.data(), salt, saltLen);

    uint8_t u[32], t[32];
    while (produced < outLen) {
        detail::storeBe32(saltBlock.data() + saltLen, blockIndex);
        fastHmac(saltBlock.data(), saltBlock.size(), u);
        std::memcpy(t, u, 32);
        for (uint32_t it = 1; it < iterations; ++it) {
            fastHmac(u, 32, u);
            for (size_t j = 0; j < 32; ++j) t[j] ^= u[j];
        }
        size_t take = std::min<size_t>(32u, outLen - produced);
        std::memcpy(outKey + produced, t, take);
        produced += take;
        ++blockIndex;
    }

    secureZero(u, sizeof(u));
    secureZero(t, sizeof(t));
    secureZero(kPad, sizeof(kPad));
    secureZero(iPad, sizeof(iPad));
    secureZero(oPad, sizeof(oPad));
    secureZero(&baseInner, sizeof(baseInner));
    secureZero(&baseOuter, sizeof(baseOuter));
    if (!saltBlock.empty()) secureZero(saltBlock.data(), saltBlock.size());
}

// -----------------------------------------------------------------------------
// AES-256 (FIPS 197) + AES-256-GCM (NIST SP 800-38D)
// -----------------------------------------------------------------------------
namespace detail {

static constexpr uint8_t kAesSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

inline uint8_t xtime(uint8_t x) {
    return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

struct Aes256Key {
    uint32_t rk[60]; // 15 round keys * 4 words
};

inline void aes256ExpandKey(const uint8_t key[32], Aes256Key &out) {
    static constexpr uint8_t rcon[8] = { 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80 };
    for (int i = 0; i < 8; ++i) {
        out.rk[i] = loadBe32(key + i * 4);
    }
    for (int i = 8; i < 60; ++i) {
        uint32_t t = out.rk[i - 1];
        if ((i % 8) == 0) {
            t = (static_cast<uint32_t>(kAesSbox[(t >> 16) & 0xffu]) << 24) |
                (static_cast<uint32_t>(kAesSbox[(t >> 8)  & 0xffu]) << 16) |
                (static_cast<uint32_t>(kAesSbox[t & 0xffu])         << 8)  |
                (static_cast<uint32_t>(kAesSbox[(t >> 24) & 0xffu]));
            t ^= static_cast<uint32_t>(rcon[(i / 8) - 1]) << 24;
        } else if ((i % 8) == 4) {
            t = (static_cast<uint32_t>(kAesSbox[(t >> 24) & 0xffu]) << 24) |
                (static_cast<uint32_t>(kAesSbox[(t >> 16) & 0xffu]) << 16) |
                (static_cast<uint32_t>(kAesSbox[(t >> 8)  & 0xffu]) << 8)  |
                (static_cast<uint32_t>(kAesSbox[t & 0xffu]));
        }
        out.rk[i] = out.rk[i - 8] ^ t;
    }
}

inline void aes256EncryptBlock(const Aes256Key &k, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    std::memcpy(s, in, 16);

    auto addRoundKey = [&](int r) {
        for (int c = 0; c < 4; ++c) {
            uint32_t w = k.rk[r * 4 + c];
            s[c * 4 + 0] ^= static_cast<uint8_t>((w >> 24) & 0xffu);
            s[c * 4 + 1] ^= static_cast<uint8_t>((w >> 16) & 0xffu);
            s[c * 4 + 2] ^= static_cast<uint8_t>((w >> 8)  & 0xffu);
            s[c * 4 + 3] ^= static_cast<uint8_t>(w & 0xffu);
        }
    };

    addRoundKey(0);
    for (int round = 1; round <= 14; ++round) {
        // SubBytes
        for (int i = 0; i < 16; ++i) s[i] = kAesSbox[s[i]];
        // ShiftRows (column-major state)
        uint8_t t;
        t = s[1];  s[1]  = s[5];  s[5]  = s[9];  s[9]  = s[13]; s[13] = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7];  s[7]  = s[3];  s[3]  = t;
        // MixColumns (rounds 1..13)
        if (round < 14) {
            for (int c = 0; c < 4; ++c) {
                uint8_t a0 = s[c * 4 + 0], a1 = s[c * 4 + 1];
                uint8_t a2 = s[c * 4 + 2], a3 = s[c * 4 + 3];
                uint8_t x = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
                s[c * 4 + 0] ^= static_cast<uint8_t>(x ^ xtime(static_cast<uint8_t>(a0 ^ a1)));
                s[c * 4 + 1] ^= static_cast<uint8_t>(x ^ xtime(static_cast<uint8_t>(a1 ^ a2)));
                s[c * 4 + 2] ^= static_cast<uint8_t>(x ^ xtime(static_cast<uint8_t>(a2 ^ a3)));
                s[c * 4 + 3] ^= static_cast<uint8_t>(x ^ xtime(static_cast<uint8_t>(a3 ^ a0)));
            }
        }
        addRoundKey(round);
    }
    std::memcpy(out, s, 16);
    secureZero(s, sizeof(s));
}

// Multiply in GF(2^128) per NIST SP 800-38D Algorithm 1
inline void ghashMul(uint8_t x[16], const uint8_t h[16]) {
    uint8_t z[16] = {};
    uint8_t v[16];
    std::memcpy(v, h, 16);
    for (int i = 0; i < 128; ++i) {
        if ((x[i >> 3] >> (7 - (i & 7))) & 1u) {
            for (int j = 0; j < 16; ++j) z[j] ^= v[j];
        }
        uint8_t lsb = v[15] & 1u;
        for (int j = 15; j > 0; --j) {
            v[j] = static_cast<uint8_t>((v[j] >> 1) | ((v[j - 1] & 1u) << 7));
        }
        v[0] >>= 1;
        if (lsb) v[0] ^= 0xe1u;
    }
    std::memcpy(x, z, 16);
}

inline void ghashUpdate(uint8_t y[16], const uint8_t h[16], const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        size_t take = std::min<size_t>(16u, len - off);
        for (size_t i = 0; i < take; ++i) y[i] ^= data[off + i];
        ghashMul(y, h);
        off += take;
    }
}

inline void gcmInc32(uint8_t ctr[16]) {
    uint32_t v = loadBe32(ctr + 12) + 1u;
    storeBe32(ctr + 12, v);
}

} // namespace detail

inline bool aes256GcmEncrypt(const uint8_t key[32],
                             const uint8_t iv[12],
                             const uint8_t *aad, size_t aadLen,
                             const uint8_t *plain, size_t plainLen,
                             std::vector<uint8_t> &outCipher,
                             uint8_t outTag[16]) {
    detail::Aes256Key ak;
    detail::aes256ExpandKey(key, ak);

    uint8_t zero[16] = {};
    uint8_t h[16] = {};
    detail::aes256EncryptBlock(ak, zero, h);

    uint8_t j0[16] = {};
    std::memcpy(j0, iv, 12);
    j0[15] = 1u;

    uint8_t ctr[16];
    std::memcpy(ctr, j0, 16);

    outCipher.resize(plainLen);
    size_t off = 0;
    uint8_t ks[16];
    while (off < plainLen) {
        detail::gcmInc32(ctr);
        detail::aes256EncryptBlock(ak, ctr, ks);
        size_t take = std::min<size_t>(16u, plainLen - off);
        for (size_t i = 0; i < take; ++i) {
            outCipher[off + i] = static_cast<uint8_t>(plain[off + i] ^ ks[i]);
        }
        off += take;
    }

    uint8_t s[16] = {};
    if (aad && aadLen > 0) detail::ghashUpdate(s, h, aad, aadLen);
    if (!outCipher.empty()) detail::ghashUpdate(s, h, outCipher.data(), outCipher.size());
    uint8_t lenBlock[16];
    detail::storeBe64(lenBlock,     static_cast<uint64_t>(aadLen) * 8ULL);
    detail::storeBe64(lenBlock + 8, static_cast<uint64_t>(plainLen) * 8ULL);
    detail::ghashUpdate(s, h, lenBlock, 16);

    uint8_t eJ0[16];
    detail::aes256EncryptBlock(ak, j0, eJ0);
    for (int i = 0; i < 16; ++i) outTag[i] = static_cast<uint8_t>(s[i] ^ eJ0[i]);

    secureZero(&ak, sizeof(ak));
    secureZero(h, sizeof(h));
    secureZero(ks, sizeof(ks));
    secureZero(eJ0, sizeof(eJ0));
    return true;
}

inline bool aes256GcmDecrypt(const uint8_t key[32],
                             const uint8_t iv[12],
                             const uint8_t *aad, size_t aadLen,
                             const uint8_t *cipher, size_t cipherLen,
                             const uint8_t tag[16],
                             std::vector<uint8_t> &outPlain) {
    detail::Aes256Key ak;
    detail::aes256ExpandKey(key, ak);

    uint8_t zero[16] = {};
    uint8_t h[16] = {};
    detail::aes256EncryptBlock(ak, zero, h);

    uint8_t j0[16] = {};
    std::memcpy(j0, iv, 12);
    j0[15] = 1u;

    uint8_t s[16] = {};
    if (aad && aadLen > 0) detail::ghashUpdate(s, h, aad, aadLen);
    if (cipher && cipherLen > 0) detail::ghashUpdate(s, h, cipher, cipherLen);
    uint8_t lenBlock[16];
    detail::storeBe64(lenBlock,     static_cast<uint64_t>(aadLen) * 8ULL);
    detail::storeBe64(lenBlock + 8, static_cast<uint64_t>(cipherLen) * 8ULL);
    detail::ghashUpdate(s, h, lenBlock, 16);

    uint8_t eJ0[16];
    detail::aes256EncryptBlock(ak, j0, eJ0);
    uint8_t expectedTag[16];
    for (int i = 0; i < 16; ++i) expectedTag[i] = static_cast<uint8_t>(s[i] ^ eJ0[i]);

    bool tagOk = constantTimeEqual(expectedTag, tag, 16);
    if (!tagOk) {
        outPlain.clear();
        secureZero(&ak, sizeof(ak));
        secureZero(h, sizeof(h));
        secureZero(eJ0, sizeof(eJ0));
        secureZero(expectedTag, sizeof(expectedTag));
        return false;
    }

    uint8_t ctr[16];
    std::memcpy(ctr, j0, 16);
    outPlain.resize(cipherLen);
    size_t off = 0;
    uint8_t ks[16];
    while (off < cipherLen) {
        detail::gcmInc32(ctr);
        detail::aes256EncryptBlock(ak, ctr, ks);
        size_t take = std::min<size_t>(16u, cipherLen - off);
        for (size_t i = 0; i < take; ++i) {
            outPlain[off + i] = static_cast<uint8_t>(cipher[off + i] ^ ks[i]);
        }
        off += take;
    }

    secureZero(&ak, sizeof(ak));
    secureZero(h, sizeof(h));
    secureZero(ks, sizeof(ks));
    secureZero(eJ0, sizeof(eJ0));
    secureZero(expectedTag, sizeof(expectedTag));
    return true;
}

// -----------------------------------------------------------------------------
// Hex Utilities
// -----------------------------------------------------------------------------
inline std::string toHex(const uint8_t *data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2u);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0fu]);
        out.push_back(kHex[data[i] & 0x0fu]);
    }
    return out;
}

inline int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline bool fromHex(const std::string &hex, std::vector<uint8_t> &out) {
    if ((hex.size() & 1u) != 0u) return false;
    out.clear();
    out.reserve(hex.size() / 2u);
    for (size_t i = 0; i < hex.size(); i += 2u) {
        int hi = hexNibble(hex[i]);
        int lo = hexNibble(hex[i + 1u]);
        if (hi < 0 || lo < 0) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

// -----------------------------------------------------------------------------
// PIN & 3x3 Pattern Normalization
// -----------------------------------------------------------------------------
inline bool normalizePin(const std::string &in, std::string &out) {
    out.clear();
    if (in.size() < kMinPinLen || in.size() > kMaxPinLen) return false;
    for (char c : in) {
        if (c < '0' || c > '9') return false;
    }
    out = in;
    return true;
}

// Return collinear midpoint node (0..8) between a and b, or -1 if none.
// Grid:
//   0 1 2
//   3 4 5
//   6 7 8
inline int patternMidpoint(uint8_t a, uint8_t b) {
    if (a > 8u || b > 8u || a == b) return -1;
    int ar = static_cast<int>(a / 3u), ac = static_cast<int>(a % 3u);
    int br = static_cast<int>(b / 3u), bc = static_cast<int>(b % 3u);
    int dr = ar - br;
    int dc = ac - bc;
    if ((dr == 0 && (dc == 2 || dc == -2)) ||
        (dc == 0 && (dr == 2 || dr == -2)) ||
        ((dr == 2 || dr == -2) && (dc == 2 || dc == -2))) {
        int mr = (ar + br) / 2;
        int mc = (ac + bc) / 2;
        return mr * 3 + mc;
    }
    return -1;
}

inline bool normalizePattern(const std::vector<uint8_t> &raw, std::vector<uint8_t> &out) {
    out.clear();
    bool visited[9] = {};
    for (uint8_t node : raw) {
        if (node > 8u) {
            out.clear();
            return false;
        }
        if (visited[node]) continue;
        if (!out.empty()) {
            int mid = patternMidpoint(out.back(), node);
            if (mid >= 0 && !visited[mid]) {
                visited[mid] = true;
                out.push_back(static_cast<uint8_t>(mid));
            }
        }
        visited[node] = true;
        out.push_back(node);
    }
    if (out.size() < kMinPatternNodes || out.size() > kMaxPatternNodes) {
        out.clear();
        return false;
    }
    return true;
}

inline std::string patternToCanonicalString(const std::vector<uint8_t> &norm) {
    std::string s;
    for (size_t i = 0; i < norm.size(); ++i) {
        if (i > 0) s.push_back('-');
        s.push_back(static_cast<char>('0' + norm[i]));
    }
    return s;
}

inline bool parsePatternString(const std::string &in, std::vector<uint8_t> &outRaw) {
    outRaw.clear();
    for (char c : in) {
        if (c >= '0' && c <= '8') {
            outRaw.push_back(static_cast<uint8_t>(c - '0'));
        } else if (c == '-' || c == ',' || c == ' ') {
            continue;
        } else {
            outRaw.clear();
            return false;
        }
    }
    return !outRaw.empty();
}

// -----------------------------------------------------------------------------
// Vault v1 Envelope (Dual-slot: PIN + Pattern + UI Prefs)
// -----------------------------------------------------------------------------
struct VaultSlot {
    bool                 enabled    = false;
    uint32_t             iterations = kDefaultPbkdf2Iters;
    uint32_t             pinLength  = 4u; // meaningful for PIN slot (4..8)
    uint8_t              salt[kSaltLen] = {};
    uint8_t              iv[kIvLen]     = {};
    std::vector<uint8_t> ciphertext;
    uint8_t              tag[kTagLen]   = {};
};

struct VaultEnvelope {
    uint32_t    version       = kVaultVersion;
    std::string username;
    std::string defaultMode   = "pin";    // "pin" | "pattern"
    std::string handedness    = "center"; // "center" | "left" | "right"
    bool        hidePattern   = false;
    VaultSlot   pinSlot;
    VaultSlot   patternSlot;
};

inline std::string makeVaultAad(const std::string &username,
                                const std::string &hwUuid,
                                uint32_t version,
                                const char *slotName) {
    return username + "|" + hwUuid + "|v" + std::to_string(version) + "|" + slotName;
}

inline bool encryptSlot(const std::string &secret,
                        const std::string &password,
                        const std::string &username,
                        const std::string &hwUuid,
                        const char *slotName,
                        const uint8_t salt[kSaltLen],
                        const uint8_t iv[kIvLen],
                        uint32_t iterations,
                        VaultSlot &outSlot) {
    if (secret.empty() || password.empty() || username.empty() || hwUuid.empty()) return false;
    if (iterations < kMinPbkdf2Iters) return false;

    uint8_t kek[kKeyLen];
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>(secret.data()), secret.size(),
                     salt, kSaltLen, iterations, kek, kKeyLen);

    std::string aad = makeVaultAad(username, hwUuid, kVaultVersion, slotName);
    outSlot.enabled = true;
    outSlot.iterations = iterations;
    std::memcpy(outSlot.salt, salt, kSaltLen);
    std::memcpy(outSlot.iv, iv, kIvLen);

    bool ok = aes256GcmEncrypt(
        kek, iv,
        reinterpret_cast<const uint8_t *>(aad.data()), aad.size(),
        reinterpret_cast<const uint8_t *>(password.data()), password.size(),
        outSlot.ciphertext, outSlot.tag);
    secureZero(kek, sizeof(kek));
    return ok;
}

inline bool decryptSlot(const VaultSlot &slot,
                        const std::string &secret,
                        const std::string &username,
                        const std::string &hwUuid,
                        uint32_t version,
                        const char *slotName,
                        std::string &outPassword) {
    secureZeroString(outPassword);
    if (!slot.enabled || secret.empty() || slot.ciphertext.empty()) return false;
    if (slot.iterations < kMinPbkdf2Iters) return false;

    uint8_t kek[kKeyLen];
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>(secret.data()), secret.size(),
                     slot.salt, kSaltLen, slot.iterations, kek, kKeyLen);

    std::string aad = makeVaultAad(username, hwUuid, version, slotName);
    std::vector<uint8_t> plain;
    bool ok = aes256GcmDecrypt(
        kek, slot.iv,
        reinterpret_cast<const uint8_t *>(aad.data()), aad.size(),
        slot.ciphertext.data(), slot.ciphertext.size(),
        slot.tag, plain);
    secureZero(kek, sizeof(kek));
    if (!ok) return false;

    outPassword.assign(reinterpret_cast<const char *>(plain.data()), plain.size());
    if (!plain.empty()) secureZero(plain.data(), plain.size());
    return true;
}

// -----------------------------------------------------------------------------
// Minimal Strict JSON Serialization / Parsing (zero external dependencies)
// -----------------------------------------------------------------------------
namespace json_detail {

inline std::string escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (static_cast<unsigned char>(c) >= 0x20u) out.push_back(c);
    }
    return out;
}

inline bool findJsonString(const std::string &json, const std::string &key, std::string &out) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string val;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '\\') {
            if (pos >= json.size()) return false;
            val.push_back(json[pos++]);
        } else if (c == '"') {
            out = val;
            return true;
        } else {
            val.push_back(c);
        }
    }
    return false;
}

inline bool findJsonU64(const std::string &json, const std::string &key, uint64_t &out) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || !std::isdigit(static_cast<unsigned char>(json[pos]))) return false;
    char *end = nullptr;
    unsigned long long v = std::strtoull(json.c_str() + pos, &end, 10);
    if (!end || end == json.c_str() + pos) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

inline bool findJsonBool(const std::string &json, const std::string &key, bool &out) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (json.compare(pos, 4, "true") == 0)  { out = true;  return true; }
    if (json.compare(pos, 5, "false") == 0) { out = false; return true; }
    return false;
}

inline bool extractJsonObject(const std::string &json, const std::string &key, std::string &outObj) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find('{', pos + pat.size());
    if (pos == std::string::npos) return false;
    int depth = 0;
    bool inStr = false;
    for (size_t i = pos; i < json.size(); ++i) {
        char c = json[i];
        if (inStr) {
            if (c == '\\') { ++i; continue; }
            if (c == '"') inStr = false;
        } else {
            if (c == '"') inStr = true;
            else if (c == '{') ++depth;
            else if (c == '}') {
                --depth;
                if (depth == 0) {
                    outObj = json.substr(pos, i - pos + 1u);
                    return true;
                }
            }
        }
    }
    return false;
}

inline std::string serializeSlot(const VaultSlot &s) {
    std::string out = "{\n";
    out += "    \"enabled\": " + std::string(s.enabled ? "true" : "false") + ",\n";
    out += "    \"iterations\": " + std::to_string(s.iterations) + ",\n";
    out += "    \"pinLength\": " + std::to_string(s.pinLength) + ",\n";
    out += "    \"salt\": \"" + toHex(s.salt, kSaltLen) + "\",\n";
    out += "    \"iv\": \"" + toHex(s.iv, kIvLen) + "\",\n";
    out += "    \"ciphertext\": \"" + toHex(s.ciphertext.data(), s.ciphertext.size()) + "\",\n";
    out += "    \"tag\": \"" + toHex(s.tag, kTagLen) + "\"\n";
    out += "  }";
    return out;
}

inline bool parseSlot(const std::string &obj, VaultSlot &out) {
    out = VaultSlot{};
    bool en = false;
    if (!findJsonBool(obj, "enabled", en)) return false;
    out.enabled = en;
    if (!en) return true;

    uint64_t iters = 0, pinLen = 4;
    if (!findJsonU64(obj, "iterations", iters) || iters < kMinPbkdf2Iters || iters > 5000000ULL) return false;
    (void)findJsonU64(obj, "pinLength", pinLen);
    out.iterations = static_cast<uint32_t>(iters);
    out.pinLength = static_cast<uint32_t>(pinLen);

    std::string saltHex, ivHex, ctHex, tagHex;
    if (!findJsonString(obj, "salt", saltHex) ||
        !findJsonString(obj, "iv", ivHex) ||
        !findJsonString(obj, "ciphertext", ctHex) ||
        !findJsonString(obj, "tag", tagHex)) {
        return false;
    }
    std::vector<uint8_t> saltB, ivB, ctB, tagB;
    if (!fromHex(saltHex, saltB) || saltB.size() != kSaltLen) return false;
    if (!fromHex(ivHex, ivB)     || ivB.size()   != kIvLen)   return false;
    if (!fromHex(ctHex, ctB)     || ctB.empty())              return false;
    if (!fromHex(tagHex, tagB)   || tagB.size()  != kTagLen)  return false;

    std::memcpy(out.salt, saltB.data(), kSaltLen);
    std::memcpy(out.iv, ivB.data(), kIvLen);
    out.ciphertext = std::move(ctB);
    std::memcpy(out.tag, tagB.data(), kTagLen);
    return true;
}

} // namespace json_detail

inline std::string serializeVaultJson(const VaultEnvelope &v) {
    std::string out = "{\n";
    out += "  \"version\": " + std::to_string(v.version) + ",\n";
    out += "  \"username\": \"" + json_detail::escape(v.username) + "\",\n";
    out += "  \"defaultMode\": \"" + json_detail::escape(v.defaultMode) + "\",\n";
    out += "  \"handedness\": \"" + json_detail::escape(v.handedness) + "\",\n";
    out += "  \"hidePattern\": " + std::string(v.hidePattern ? "true" : "false") + ",\n";
    out += "  \"pinSlot\": " + json_detail::serializeSlot(v.pinSlot) + ",\n";
    out += "  \"patternSlot\": " + json_detail::serializeSlot(v.patternSlot) + "\n";
    out += "}\n";
    return out;
}

inline bool parseVaultJson(const std::string &json, VaultEnvelope &out) {
    out = VaultEnvelope{};
    uint64_t ver = 0;
    if (!json_detail::findJsonU64(json, "version", ver) || ver != kVaultVersion) return false;
    out.version = static_cast<uint32_t>(ver);
    if (!json_detail::findJsonString(json, "username", out.username) || out.username.empty()) return false;

    std::string mode = "pin";
    if (json_detail::findJsonString(json, "defaultMode", mode)) {
        if (mode == "pin" || mode == "pattern") out.defaultMode = mode;
    }
    std::string hand = "center";
    if (json_detail::findJsonString(json, "handedness", hand)) {
        if (hand == "center" || hand == "left" || hand == "right") out.handedness = hand;
    }
    bool hp = false;
    if (json_detail::findJsonBool(json, "hidePattern", hp)) out.hidePattern = hp;

    std::string pinObj, patObj;
    if (!json_detail::extractJsonObject(json, "pinSlot", pinObj) ||
        !json_detail::parseSlot(pinObj, out.pinSlot)) {
        return false;
    }
    if (!json_detail::extractJsonObject(json, "patternSlot", patObj) ||
        !json_detail::parseSlot(patObj, out.patternSlot)) {
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
// Anti-Bruteforce Persistent Lockout State Machine (Clock-Rollback Safe)
// -----------------------------------------------------------------------------
struct LockoutState {
    uint32_t failCount           = 0u;
    int64_t  lockoutUntilEpoch   = 0;
    int64_t  lastAttemptEpoch    = 0;
    uint32_t lastCooldownSec     = 0u;
    bool     forceNativePassword = false;
};

struct LockoutDecision {
    bool     allowed             = true;
    bool     forceNativePassword = false;
    uint32_t cooldownRemaining   = 0u;
    uint32_t failCount           = 0u;
    uint32_t triesUntilNextLock  = kLockoutTier1Fails;
};

inline uint32_t computeTriesUntilNextLock(uint32_t failCount) {
    if (failCount < kLockoutTier1Fails) return kLockoutTier1Fails - failCount;
    if (failCount < kLockoutTier2Fails) return kLockoutTier2Fails - failCount;
    if (failCount < kLockoutForceNativeFails) return kLockoutForceNativeFails - failCount;
    return 0u;
}

inline LockoutDecision evaluateLockout(const LockoutState &st, int64_t nowEpoch) {
    LockoutDecision d;
    d.failCount = st.failCount;
    d.triesUntilNextLock = computeTriesUntilNextLock(st.failCount);
    if (st.forceNativePassword || st.failCount >= kLockoutForceNativeFails) {
        d.allowed = false;
        d.forceNativePassword = true;
        d.cooldownRemaining = 0u;
        return d;
    }
    if (st.lockoutUntilEpoch > 0) {
        // Clock rollback guard: if system clock moved backward before lastAttemptEpoch,
        // never let rollback shorten or bypass an active cooldown!
        int64_t effectiveNow = nowEpoch;
        if (st.lastAttemptEpoch > 0 && nowEpoch < st.lastAttemptEpoch) {
            effectiveNow = st.lastAttemptEpoch;
        }
        if (effectiveNow < st.lockoutUntilEpoch) {
            int64_t rem = st.lockoutUntilEpoch - effectiveNow;
            uint32_t maxCap = (st.failCount >= kLockoutTier2Fails) ? kLockoutTier2Sec : kLockoutTier1Sec;
            if (rem > static_cast<int64_t>(maxCap)) rem = static_cast<int64_t>(maxCap);
            d.allowed = false;
            d.cooldownRemaining = static_cast<uint32_t>(rem);
            return d;
        }
    }
    d.allowed = true;
    return d;
}

inline LockoutDecision recordFailedAttempt(LockoutState &st, int64_t nowEpoch) {
    // Advance effective time monotonically for rollback safety
    int64_t effectiveNow = (st.lastAttemptEpoch > nowEpoch) ? st.lastAttemptEpoch : nowEpoch;
    st.lastAttemptEpoch = effectiveNow;
    st.failCount++;

    if (st.failCount >= kLockoutForceNativeFails) {
        st.forceNativePassword = true;
        st.lockoutUntilEpoch = 0;
        st.lastCooldownSec = 0;
    } else if (st.failCount >= kLockoutTier2Fails) {
        st.lastCooldownSec = kLockoutTier2Sec;
        st.lockoutUntilEpoch = effectiveNow + static_cast<int64_t>(kLockoutTier2Sec);
    } else if (st.failCount >= kLockoutTier1Fails) {
        st.lastCooldownSec = kLockoutTier1Sec;
        st.lockoutUntilEpoch = effectiveNow + static_cast<int64_t>(kLockoutTier1Sec);
    }
    return evaluateLockout(st, effectiveNow);
}

inline void recordSuccessfulAuth(LockoutState &st, int64_t nowEpoch) {
    st.failCount = 0u;
    st.lockoutUntilEpoch = 0;
    st.lastCooldownSec = 0u;
    st.forceNativePassword = false;
    st.lastAttemptEpoch = nowEpoch;
}

inline std::string serializeLockoutJson(const LockoutState &st) {
    std::string out = "{\n";
    out += "  \"failCount\": " + std::to_string(st.failCount) + ",\n";
    out += "  \"lockoutUntilEpoch\": " + std::to_string(st.lockoutUntilEpoch) + ",\n";
    out += "  \"lastAttemptEpoch\": " + std::to_string(st.lastAttemptEpoch) + ",\n";
    out += "  \"lastCooldownSec\": " + std::to_string(st.lastCooldownSec) + ",\n";
    out += "  \"forceNativePassword\": " + std::string(st.forceNativePassword ? "true" : "false") + "\n";
    out += "}\n";
    return out;
}

inline bool parseLockoutJson(const std::string &json, LockoutState &out) {
    out = LockoutState{};
    uint64_t fc = 0, lu = 0, la = 0, lc = 0;
    bool fn = false;
    if (!json_detail::findJsonU64(json, "failCount", fc)) return false;
    if (!json_detail::findJsonU64(json, "lockoutUntilEpoch", lu)) return false;
    if (!json_detail::findJsonU64(json, "lastAttemptEpoch", la)) return false;
    (void)json_detail::findJsonU64(json, "lastCooldownSec", lc);
    if (!json_detail::findJsonBool(json, "forceNativePassword", fn)) return false;
    out.failCount = static_cast<uint32_t>(fc);
    out.lockoutUntilEpoch = static_cast<int64_t>(lu);
    out.lastAttemptEpoch = static_cast<int64_t>(la);
    out.lastCooldownSec = static_cast<uint32_t>(lc);
    out.forceNativePassword = fn;
    return true;
}

// -----------------------------------------------------------------------------
// Cold-Boot Dev AutoLogin Helpers (Zero Kernel/Apple-Framework Dependencies)
// -----------------------------------------------------------------------------
// Matches Apple loginwindow's /etc/kcpassword cyclic 11-byte XOR obfuscation
// (verified against work/UniXNU/scripts/make-macos-data-seed.py).
inline bool decodeKcPassword(const uint8_t *raw, size_t len, std::string &outPassword) {
    outPassword.clear();
    if (!raw || len == 0 || len > 4096) return false;
    static constexpr uint8_t kKey[11] = {
        0x7Du, 0x89u, 0x52u, 0x23u, 0xD2u, 0xBCu, 0xDDu, 0xEAu, 0xA3u, 0xB9u, 0x1Fu
    };
    outPassword.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        uint8_t ch = static_cast<uint8_t>(raw[i] ^ kKey[i % sizeof(kKey)]);
        if (ch == 0u) {
            break;
        }
        outPassword.push_back(static_cast<char>(ch));
    }
    if (outPassword.empty()) {
        secureZeroString(outPassword);
        return false;
    }
    return true;
}

// Exact whitespace-delimited boot-arg matcher (e.g. key="autologin", expectedVal="1").
inline bool bootArgsHasFlag(const std::string &bootArgs, const char *key, const char *expectedVal) {
    if (!key || !*key || !expectedVal) return false;
    const std::string needle = std::string(key) + "=" + expectedVal;
    size_t i = 0;
    const size_t n = bootArgs.size();
    while (i < n) {
        while (i < n && (bootArgs[i] == ' ' || bootArgs[i] == '\t' || bootArgs[i] == '\r' || bootArgs[i] == '\n')) {
            ++i;
        }
        size_t start = i;
        while (i < n && bootArgs[i] != ' ' && bootArgs[i] != '\t' && bootArgs[i] != '\r' && bootArgs[i] != '\n') {
            ++i;
        }
        if (i - start == needle.size() && bootArgs.compare(start, needle.size(), needle) == 0) {
            return true;
        }
    }
    return false;
}

// Pure policy gate for cold-boot dev auto-login (all 4 guards must hold).
inline bool shouldAllowColdBootAutoLogin(bool bootArgEnabled,
                                         bool autoLoginEnabled,
                                         bool markerPresent,
                                         bool isSecurityAgentHelper) {
    return bootArgEnabled && autoLoginEnabled && !markerPresent && isSecurityAgentHelper;
}

// -----------------------------------------------------------------------------
// Who Is Asking on the Socket
// -----------------------------------------------------------------------------
// The socket is open to every program; opd-unlockd asks the kernel for the user and, by the audit token, for the path of the one that is connected.
//
// Lock screen: SecurityAgentHelper, the system's program that loads OPDUnlockPlugin. Its folder below /System/Library is not written down anywhere we
// could check, so only that part is demanded, besides the two names that the check has always looked for. Nobody can put a file there while SIP is on.
// The user belongs to it as well: the system runs the helper as _securityagent, and a program of a person could connect, keep a copy of the
// connection and then become the real helper by exec(). It keeps its own user when it does that.
//
// Control centre: exactly its place in /Applications. This keeps out other programs, no more. Administrators may write to /Applications, the app is
// signed ad hoc (or with a local dev cert) without Hardened Runtime, so a privileged/same-UID attacker could replace it or inject into it.
// Destructive or vault-mutating operations (enable_authdb, disable_authdb, setup_pin, setup_pattern) therefore always require the macOS password.
// Native Aqua lock-screen PIN/pattern unlock (`keyboardHost`) relaxes the read-only boundary ONLY while the active foreground console GUI session
// matches the vault owner UID + GUI audit session ID AND `consoleLockEvidenceConfirmed()` holds both before and after verification.
constexpr char kControlCentreProgram[] = "/Applications/OPDTouchControl.app/Contents/MacOS/OPDTouchControl";
constexpr uint32_t kFirstPersonUid = 500u;   // below: root and the system's own accounts

struct PeerRights {
    bool root = false;
    bool lockScreen = false;      // gets the macOS password after a right PIN or pattern
    bool controlCentre = false;
    // The same OPDTouchControl program hosting the native-lock-screen keyboard: it may run
    // PIN/pattern attempts while the Aqua session is locked, and may receive the decrypted
    // macOS password in exactly that state (it injects it into the SecurityAgent
    // password field over HID and discards it without persisting).
    bool keyboardHost = false;
    // The touch screen and the orientation of the lock screen: for every account of the system, so that they work even if a later macOS keeps the
    // helper somewhere else and `lockScreen` is false.
    bool screenControls = false;
};

inline PeerRights peerRights(uint32_t uid, const std::string &program) {
    PeerRights r;
    const std::string system = "/System/Library/";
    const bool ofSystem = uid < kFirstPersonUid;
    r.root = uid == 0u;
    r.lockScreen = ofSystem && program.compare(0, system.size(), system) == 0 &&
                   program.find("/SecurityAgent.bundle/") != std::string::npos &&
                   program.find("SecurityAgentHelper") != std::string::npos;
    r.controlCentre = program == kControlCentreProgram;
    r.keyboardHost = r.controlCentre && uid >= kFirstPersonUid;
    r.screenControls = ofSystem;
    return r;
}

// True when the caller is an always-privileged pre-login/lock auth peer (root or
// SecurityAgentHelper). The Aqua-session keyboardHost peer is NOT unconditionally
// allowed — it MUST pass checkSecretVerifyAccess() with both a locked session AND
// matching vault-owner UID so an unlocked desktop or another local user can never
// probe PINs, burn lockout attempts, or receive the decrypted password.
inline bool mayTrySecret(const PeerRights &r) { return r.root || r.lockScreen; }

enum class SecretVerifyAccess : uint8_t {
    Allowed = 0,
    HelperUnrecognised = 1,
    LockHostInactive = 2,
};

// Active console session verification facts for an Aqua-session keyboardHost peer.
// All four fields must hold simultaneously so neither an unlocked desktop, a switched-out
// background user session, another local UID, nor a non-GUI/SSH audit session can ever
// verify PINs or receive the decrypted macOS password.
struct KeyboardHostSessionMatch {
    bool consoleLocked = false;
    bool onConsole = false;
    bool uidMatchesOwner = false;
    bool auditMatchesConsole = false;
};

// Raw IORegistry console lock signals for the foreground console user entry.
// macOS deletes CGSSessionScreenIsLocked upon unlock while IOConsoleLocked alone
// can remain true during startup or an incomplete console/login handoff.
struct ConsoleLockEvidence {
    bool ioConsoleLocked = false;
    bool hasSessionScreenLocked = false;
    bool sessionScreenLocked = false;
    bool hasLoginDone = false;
    bool loginDone = false;
};

// Fail-closed lock confirmation: require IOConsoleLocked, an explicitly present
// CGSSessionScreenIsLocked == true, and an explicitly present kCGSessionLoginDoneKey == true.
inline bool consoleLockEvidenceConfirmed(const ConsoleLockEvidence &ev) {
    return ev.ioConsoleLocked &&
           ev.hasSessionScreenLocked && ev.sessionScreenLocked &&
           ev.hasLoginDone && ev.loginDone;
}

inline bool keyboardHostSessionAuthorized(const KeyboardHostSessionMatch &m) {
    return m.consoleLocked && m.onConsole && m.uidMatchesOwner && m.auditMatchesConsole;
}

inline SecretVerifyAccess checkSecretVerifyAccess(
    const PeerRights &r,
    bool isCurtainOwner,
    const KeyboardHostSessionMatch &session
) {
    if (r.root || r.lockScreen || isCurtainOwner) {
        return SecretVerifyAccess::Allowed;
    }
    if (r.keyboardHost) {
        return keyboardHostSessionAuthorized(session)
            ? SecretVerifyAccess::Allowed
            : SecretVerifyAccess::LockHostInactive;
    }
    return SecretVerifyAccess::HelperUnrecognised;
}

enum class FaceVerifyAccess : uint8_t {
    Allowed = 0,
    Unauthorized = 1,
    LockHostInactive = 2,
};

// Peer authorization gate for `verify_face`:
//   - root, SecurityAgentHelper (`lockScreen`), and verified Hot Curtain owner are allowed directly.
//   - Aqua-session `keyboardHost` (native lock-screen host in OPDTouchControl) is allowed ONLY
//     while the foreground console GUI session is verifiably locked and matches owner UID + audit.
inline FaceVerifyAccess checkFaceVerifyAccess(
    const PeerRights &r,
    bool isCurtainOwner,
    const KeyboardHostSessionMatch &session
) {
    if (r.root || r.lockScreen || isCurtainOwner) {
        return FaceVerifyAccess::Allowed;
    }
    if (r.keyboardHost) {
        return keyboardHostSessionAuthorized(session)
            ? FaceVerifyAccess::Allowed
            : FaceVerifyAccess::LockHostInactive;
    }
    return FaceVerifyAccess::Unauthorized;
}

// Peer authorization gate for `cancel_face`:
//   - root, SecurityAgentHelper (`lockScreen`), and verified Hot Curtain owner may always cancel.
//   - Aqua-session `keyboardHost` may cancel an active face scan initiated by its own PID, OR
//     record a scanId-scoped pre-spawn cancel latch when no other caller's worker is active.
inline bool mayCancelFaceScan(
    const PeerRights &r,
    bool isCurtainOwner,
    int32_t peerPid,
    int32_t activeFaceCallerPid
) {
    if (r.root || r.lockScreen || isCurtainOwner) {
        return true;
    }
    if (!r.keyboardHost || peerPid <= 1) {
        return false;
    }
    // Never allow one keyboardHost PID to interfere with another caller's active scan.
    return activeFaceCallerPid <= 1 || peerPid == activeFaceCallerPid;
}

// Decides whether an authorized `cancel_face` request should kill the currently
// running `opd-face-worker`. Only an unscoped cancel (`reqScanId == 0`, e.g.
// root / curtain / hardware screenOff) may kill any active worker; a scoped
// native-lock cancel (`reqScanId != 0`) MUST match `activeScanId` exactly so a
// late native cancel can never kill a Hot Curtain or SecurityAgentHelper scan
// whose `activeScanId == 0`.
inline bool shouldKillActiveFaceWorker(
    bool faceAuthInProgress,
    uint64_t reqScanId,
    uint64_t activeScanId
) {
    if (!faceAuthInProgress) return false;
    if (reqScanId != 0ULL) {
        return reqScanId == activeScanId;
    }
    return true;
}

// Pure race guard checked inside opd-unlockd right before spawning opd-face-worker:
//   - Aborts with ScreenOff if hardware screenOff incremented since verify_face began.
//   - Aborts with Cancelled if the same keyboardHost PID sent cancel_face for a scanId
//     >= reqScanId (closing pre-vault -> mutex handoff races without millisecond collisions
//     or cross-scan mis-cancellations).
enum class FacePreSpawnAbort : uint8_t {
    None = 0,
    ScreenOff = 1,
    Cancelled = 2,
};

inline FacePreSpawnAbort checkFacePreSpawnAbort(
    uint64_t screenOffSeqAtStart,
    uint64_t screenOffSeqNow,
    bool isKeyboardHostOnly,
    int32_t peerPid,
    int32_t lastKeyboardCancelPid,
    uint64_t reqScanId,
    uint64_t lastKeyboardCancelledScanId
) {
    if (screenOffSeqNow != screenOffSeqAtStart) {
        return FacePreSpawnAbort::ScreenOff;
    }
    if (isKeyboardHostOnly && peerPid > 1 &&
        lastKeyboardCancelPid == peerPid &&
        reqScanId != 0ULL &&
        reqScanId <= lastKeyboardCancelledScanId) {
        return FacePreSpawnAbort::Cancelled;
    }
    return FacePreSpawnAbort::None;
}

// Pure post-verify abort guard checked AFTER verifyMacOSPassword() and BEFORE
// mutating RAM-face/lockout state or releasing the decrypted password:
// catches hardware screenOff or cancel_face arriving during the 50-300 ms
// OpenDirectory password verification window.
inline FacePreSpawnAbort checkFacePostVerifyAbort(
    uint64_t screenOffSeqAtStart,
    uint64_t screenOffSeqNow,
    bool hwScreenOffNow,
    bool cancelRequested
) {
    if (screenOffSeqNow != screenOffSeqAtStart || hwScreenOffNow) {
        return FacePreSpawnAbort::ScreenOff;
    }
    if (cancelRequested) {
        return FacePreSpawnAbort::Cancelled;
    }
    return FacePreSpawnAbort::None;
}

// Taking the PIN screen away: root, or the control centre together with the password of the user.
inline bool mayDisableAuthDb(const PeerRights &r, bool passwordOk) {
    return r.root || (r.controlCentre && passwordOk);
}

// -----------------------------------------------------------------------------
// Cross-Session / Cross-Reboot Display Orientation Alignment State
// -----------------------------------------------------------------------------
// Single source of truth persisted by root opd-unlockd and shared between:
//   - OPDTouchControl.app (Aqua desktop session)
//   - OPDUnlockPlugin.bundle (pre-login / lockscreen SecurityAgentHelper)
// A scale-only request can precede the first desktop orientation snapshot.
struct DisplayAlignState {
    uint32_t rotationDeg       = 0u;     // Canonical: 0, 90, 180, 270
    uint32_t scaleMilli        = 2500u;  // Effective HiDPI scale * 1000 (e.g. 2000=2.0x, 2500=2.5x, 2625=2.625x; 0=unspecified)
    bool     autoRotateEnable  = true;
    bool     rotationLocked    = false;
    bool     dynamicVolumeKeys = true;
    bool     hasSaved          = false;  // True once desktop has persisted at least one snapshot
    std::string builtinDisplayUuid;      // Optional built-in BOE OLED UUID (protects external displays in DisplaySets)
    uint32_t logicalShortPt    = 0u;     // Zero pair derives both axes from scaleMilli.
    uint32_t logicalLongPt     = 0u;
    bool     hasRotation       = false;  // A captured 0 degrees is distinct from an unknown orientation.
};

inline bool asciiCaseInsensitiveEqual(const std::string &a, const std::string &b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

// A single-display config can describe an external-only session.
inline bool shouldPatchWindowServerDisplayEntry(const std::string &entryUuid,
                                                const std::string &builtinDisplayUuid,
                                                uint32_t /*displayCount*/) {
    return !builtinDisplayUuid.empty() && asciiCaseInsensitiveEqual(entryUuid, builtinDisplayUuid);
}

// 26C5035r: SkyLight, QuartzCore and AppKit code required for fractional HiDPI.
// Keep the full preimages and replacements in sync with board/opd2515/board.toml.
inline constexpr std::array<std::string_view, 36> kFractionalHiDpiAdtTextFixups = {
    "dyld_shared_cache_arm64e.01,22aed00,00000000000000000000000000000000,031da84e9f0b0071a104005486040035",
    "dyld_shared_cache_arm64e.01,22aed10,00000000000000000000000000000000,780400b408636b3928041036081742f9",
    "dyld_shared_cache_arm64e.01,22aed20,00000000000000000000000000000000,09c280d2a9a2c4f21f0109eb81030054",
    "dyld_shared_cache_arm64e.01,22aed30,00000000000000000000000000000000,a80341f91f411af121030054a8af40f9",
    "dyld_shared_cache_arm64e.01,22aed40,00000000000000000000000000000000,1f6127f1c1020054e801391e1f411a71",
    "dyld_shared_cache_arm64e.01,22aed50,00000000000000000000000000000000,61020054c801391e1f61277101020054",
    "dyld_shared_cache_arm64e.01,22aed60,00000000000000000000000000000000,5f0015f1a10000547f801ff181010054",
    "dyld_shared_cache_arm64e.01,22aed70,00000000000000000000000000000000,0090201e060000145f0014f101010054",
    "dyld_shared_cache_arm64e.01,22aed80,00000000000000000000000000000000,7f001ef1c100005400b0201e02d28052",
    "dyld_shared_cache_arm64e.01,22aed90,00000000000000000000000000000000,033b815201102e1e02102e1eb1bd0914",
    "dyld_shared_cache_arm64e.01,251e45c,031da84e,2942f617",
    "dyld_shared_cache_arm64e.01,22efaa4,806a00bd,8b6a00bd",
    "dyld_shared_cache_arm64e.01,2486990,e06a00bd,e86a00bd",
    "dyld_shared_cache_arm64e.03,5acaad0,e00314aa37008052f4bb40f9f80f41f9,b40800b4e00314aa37008052f4bb40f9",
    "dyld_shared_cache_arm64e.03,5acab60,f44310919f7e06a9e1c31191987efe97,e10a5b2919a20a94c00300b4fb0300aa",
    "dyld_shared_cache_arm64e.03,5acab70,89224d293f01086b28c1881ae9731f32,f4431091e1c31191957efe97892a4d29",
    "dyld_shared_cache_arm64e.03,5acab80,2001271e0101271e2034a04e0004044e,e8731f32e01a40fd0040621e02102e1e",
    "dyld_shared_cache_arm64e.03,5acab90,813640fd21a4200f21d8614e0802f092,5f01086b019c221e3f01086b009c221e",
    "dyld_shared_cache_arm64e.03,5acaba0,020d084e411ca06e823240fd42a4200f,4081487a48010054e0031baae1031f2a",
    "dyld_shared_cache_arm64e.03,5acabb0,42d8614e0804e092030d084e601c626e,e2031f2af2a00a94f60300aae0031baa",
    "dyld_shared_cache_arm64e.03,5acabc0,e21a40fd03106e1e4020631e80020054,fb0316aafe5eff97db0000b49cf6ffb5",
    "dyld_shared_cache_arm64e.03,5acabd0,0802f0920401679e83e4e16e6304084e,fc031baafc6b01f9205741f920fcffb5",
    "dyld_shared_cache_arm64e.03,5acabe0,4508601e061ca04ea604086ec01ca36e,7cfbffb4e06b41f9f55eff97d8ffff17",
    "dyld_shared_cache_arm64e.03,5b3c5d4,48f342391f05007141090054621a40fd,621a40fd03106e1e4020631e20090054",
    "dyld_shared_cache_arm64e.01,252aa4c,4300791e6400791e,4300691e6400691e",
    "dyld_shared_cache_arm64e.03,5b3cac8,03106e1e4020631e800200540802f092,2020631ea00200544820601e2d080054",
    "dyld_shared_cache_arm64e.03,5b3cad8,0401679e83e4e06e6304084e4508611e,610a5b292800022ae8000035e01340f9",
    "dyld_shared_cache_arm64e.03,5b3cae8,261ca14ea604086ec11ca36e4508601e,4040621e0140201e23d90894a00700b5",
    "dyld_shared_cache_arm64e.03,5b3caf8,061ca04ea604086ec01ca36e0304185e,380000140090c24f2190c24f07000014",
    "dyld_shared_cache_arm64e.03,5abed94,885243391f050071610fff5488d240b9,88d240b96800003488524339480f0736",
    "dyld_shared_cache_arm64e.03,5abedd8,0001621e,801a40fd",
    "dyld_shared_cache_arm64e.03,5b6cad4,88524339f9031aaa1f050071c1b6ff54,88d240b96800003488524339a8b00736",
    "dyld_shared_cache_arm64e.03,5b6cb1c,0001621e,801a40fd",
    "dyld_shared_cache_arm64e.03,5b6d028,a85243391f050071,a01a40fd06000014",
    "dyld_shared_cache_arm64e.03,5abc7e0,e202621e,821a40fd",
    "dyld_shared_cache_arm64e.03,2ce675c,0010601e,00b0601e",
};

// UniXNU stores comma-delimited entries separated by NULs in /chosen/text-fixups.
// Diagnostic output uses colon-delimited tokens separated by whitespace.
inline bool adtTextFixupsSupportsFractionalHiDpi(std::string_view textFixups) {
    constexpr std::string_view separators(" \t\r\n\f\v\0", 7);
    std::array<std::string_view, 128> tokens; // XNU CS_TEXT_FIXUP_MAX
    size_t count = 0;
    while (!textFixups.empty()) {
        const auto start = textFixups.find_first_not_of(separators);
        if (start == std::string_view::npos) break;
        if (count == tokens.size()) return false;
        textFixups.remove_prefix(start);
        const auto token = textFixups.substr(0, textFixups.find_first_of(separators));
        tokens[count++] = token;
        textFixups.remove_prefix(token.size());
    }
    if (count < kFractionalHiDpiAdtTextFixups.size()) return false;

    std::array<bool, kFractionalHiDpiAdtTextFixups.size()> found{};
    for (size_t i = 0; i < count; ++i) {
        auto token = tokens[i];
        std::string normalized;
        if (token.find(':') != std::string_view::npos) {
            if (token.find(',') != std::string_view::npos) return false;
            normalized.assign(token);
            std::replace(normalized.begin(), normalized.end(), ':', ',');
            token = normalized;
        }
        for (size_t j = 0; j < kFractionalHiDpiAdtTextFixups.size(); ++j) {
            const auto expected = kFractionalHiDpiAdtTextFixups[j];
            const size_t keyLength = expected.find(',', expected.find(',') + 1) + 1;
            if (token.substr(0, keyLength) != expected.substr(0, keyLength)) continue;
            if (token != expected || found[j]) return false;
            found[j] = true;
            break;
        }
    }
    return std::all_of(found.begin(), found.end(), [](bool present) { return present; });
}

// A mapped range is one short fixup or a sequence of full 16-byte chunks.
template <size_t First, size_t N>
inline bool fractionalDisplayChunksMatch(const std::array<uint8_t, N> &bytes) {
    constexpr size_t chunkSize = std::min<size_t>(N, 16);
    static_assert(N % chunkSize == 0 && First + N / chunkSize <= kFractionalHiDpiAdtTextFixups.size());
    for (size_t i = 0; i < N / chunkSize; ++i) {
        const auto entry = kFractionalHiDpiAdtTextFixups[First + i];
        if (toHex(bytes.data() + i * chunkSize, chunkSize) != entry.substr(entry.rfind(',') + 1)) return false;
    }
    return true;
}

inline bool fractionalDisplayCodeMatches(uint32_t hook, const std::array<uint8_t, 160> &cave,
                                         uint32_t ioSurfaceStore, uint32_t metalTextureStore,
                                         const std::array<uint8_t, 8> &clearScissor) {
    return hook == 0x17f64229u && ioSurfaceStore == 0xbd006a8bu && metalTextureStore == 0xbd006ae8u &&
           fractionalDisplayChunksMatch<0>(cave) && fractionalDisplayChunksMatch<24>(clearScissor);
}

struct QuartzCoreFractionalCode {
    std::array<uint8_t, 16> guard{};
    std::array<uint8_t, 144> body{};
    std::array<uint8_t, 16> clipBounds{};
    std::array<uint8_t, 64> dirtyShape{};
    std::array<uint8_t, 16> imageGuard{};
    std::array<uint8_t, 4> imageScale{};
    std::array<uint8_t, 16> layerGuard{};
    std::array<uint8_t, 4> layerScale{};
    std::array<uint8_t, 8> layersRoi{};
    std::array<uint8_t, 4> framingScale{};
};

inline bool quartzCoreFractionalCodeMatches(const QuartzCoreFractionalCode &code) {
    return fractionalDisplayChunksMatch<13>(code.guard) &&
           fractionalDisplayChunksMatch<14>(code.body) &&
           fractionalDisplayChunksMatch<23>(code.clipBounds) &&
           fractionalDisplayChunksMatch<25>(code.dirtyShape) &&
           fractionalDisplayChunksMatch<29>(code.imageGuard) &&
           fractionalDisplayChunksMatch<30>(code.imageScale) &&
           fractionalDisplayChunksMatch<31>(code.layerGuard) &&
           fractionalDisplayChunksMatch<32>(code.layerScale) &&
           fractionalDisplayChunksMatch<33>(code.layersRoi) &&
           fractionalDisplayChunksMatch<34>(code.framingScale);
}

inline bool appKitFractionalCodeMatches(const std::array<uint8_t, 4> &boxFilterThreshold) {
    return fractionalDisplayChunksMatch<35>(boxFilterThreshold);
}

inline uint32_t normalizeDisplayRotationDeg(int deg) {
    int m = deg % 360;
    if (m < 0) m += 360;
    int q = ((m + 45) / 90) % 4;
    return static_cast<uint32_t>(q * 90);
}

inline uint32_t clampDisplayScaleMilli(uint32_t scaleMilli) {
    if (scaleMilli == 0u) return 0u;
    if (scaleMilli < 1000u) return 1000u;
    if (scaleMilli > 4000u) return 4000u;
    return scaleMilli;
}

// sync_display_state is a partial update. Desktop rotation and a CLI scale
// request can arrive separately, in either order, under the daemon state lock.
struct DisplayStateUpdate {
    bool persistScale = true;
    std::optional<uint32_t> scaleMilli;
    uint32_t logicalShortPt = 0u;
    uint32_t logicalLongPt = 0u;
    std::optional<uint32_t> rotationDeg;
    std::optional<bool> autoRotateEnable;
    std::optional<bool> rotationLocked;
    std::optional<bool> dynamicVolumeKeys;
    std::string builtinDisplayUuid;
};

inline DisplayAlignState displayStateForSync(const DisplayAlignState &previous, const DisplayStateUpdate &update) {
    DisplayAlignState next = previous;
    if (!previous.hasSaved) next.scaleMilli = 0u;
    if (update.persistScale) {
        if (update.scaleMilli) next.scaleMilli = clampDisplayScaleMilli(*update.scaleMilli);
        const bool hasPair = update.logicalShortPt && update.logicalLongPt;
        next.logicalShortPt = hasPair ? update.logicalShortPt : 0u;
        next.logicalLongPt = hasPair ? update.logicalLongPt : 0u;
    }
    if (update.rotationDeg) {
        next.rotationDeg = normalizeDisplayRotationDeg(static_cast<int>(*update.rotationDeg % 360u));
        next.hasRotation = true;
    }
    next.autoRotateEnable = update.autoRotateEnable.value_or(previous.autoRotateEnable);
    next.rotationLocked = update.rotationLocked.value_or(previous.rotationLocked);
    next.dynamicVolumeKeys = update.dynamicVolumeKeys.value_or(previous.dynamicVolumeKeys);
    if (!update.builtinDisplayUuid.empty()) next.builtinDisplayUuid = update.builtinDisplayUuid;
    next.hasSaved = true;
    return next;
}

inline uint32_t computeLockscreenTargetRotation(const DisplayAlignState &saved, int liveDisplayDeg) {
    if (saved.hasSaved && saved.hasRotation) {
        return normalizeDisplayRotationDeg(static_cast<int>(saved.rotationDeg));
    }
    return normalizeDisplayRotationDeg(liveDisplayDeg);
}

inline uint32_t computeLockscreenTargetScaleMilli(const DisplayAlignState &saved, uint32_t liveScaleMilli) {
    if (saved.hasSaved && saved.scaleMilli >= 1000u) {
        return clampDisplayScaleMilli(saved.scaleMilli);
    }
    return clampDisplayScaleMilli(liveScaleMilli);
}

inline bool validLogicalDisplaySize(uint32_t shortPt, uint32_t longPt) {
    return shortPt >= 320u && shortPt <= longPt && longPt <= 4096u;
}

// Candidate entry extracted from WindowServer DisplayAnyUserSets["Configs"][configIndex]
// for a given display UUID. WindowServer stores Configs in MRU-first order (index 0 is most recent);
// trailing entries often come from older multi-display / virtual-display sessions (including 1x unscaled).
struct DisplayConfigCandidate {
    uint32_t wide         = 0u;
    uint32_t high         = 0u;
    double   scale        = 0.0; // Missing or nonnumeric Scale is invalid.
    uint32_t displayCount = 0u;
    uint32_t configIndex  = 0u;

    bool scaleValid() const {
        return std::isfinite(scale) && scale >= 1.0 && scale <= 4.0;
    }

    uint32_t scaleMilli() const {
        if (!scaleValid()) return 0u;
        return static_cast<uint32_t>(std::llround(scale * 1000.0));
    }
};

// Compare orientation-independent logical geometry before backing. Legacy HiDPI
// entries report Scale=2 even for effective scales of 2.5 and 2.625.
inline int selectPreferredDisplayCandidateIndex(const std::vector<DisplayConfigCandidate> &candidates,
                                                uint32_t targetScaleMilli,
                                                uint32_t nativeShortPx = 1680u,
                                                bool allowFractionalScale = false,
                                                uint32_t logicalShortPt = 0u,
                                                uint32_t logicalLongPt = 0u) {
    const uint32_t target = clampDisplayScaleMilli(targetScaleMilli);
    const bool explicitSize = validLogicalDisplaySize(logicalShortPt, logicalLongPt);
    const uint64_t nativeShortMilli = uint64_t{nativeShortPx} * 1000u;
    const uint64_t nativeLongMilli = nativeShortMilli * 3u / 2u; // OPD2515 panel aspect ratio
    const uint64_t targetShort = target ? (nativeShortMilli + target / 2u) / target : 0u;
    const uint64_t targetLong = target ? (nativeLongMilli + target / 2u) / target : 0u;
    constexpr uint32_t toleranceMilli = 50u;
    auto distance = [](uint64_t a, uint64_t b) { return a > b ? a - b : b - a; };

    using Rank = std::tuple<bool, uint64_t, uint64_t, int, bool, uint32_t>;
    Rank bestRank{};
    int bestIndex = -1;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto &c = candidates[i];
        if (c.wide <= 100u || c.high <= 100u || !c.scaleValid()) continue;
        const uint32_t scale = c.scaleMilli();
        if (target > 1000u && scale <= 1000u) continue;
        // The dictionary is copied verbatim, so also catch fractions rounded to an integer.
        if (!allowFractionalScale && (scale % 1000u != 0u || c.scale != std::trunc(c.scale))) continue;

        uint64_t sizeError = 0;
        uint64_t scaleError = 0;
        const auto [shortSide, longSide] = std::minmax(c.wide, c.high);
        if (explicitSize) {
            if (shortSide != logicalShortPt || longSide != logicalLongPt) continue;
        } else if (target && nativeShortPx) {
            sizeError = distance(shortSide, targetShort) + distance(longSide, targetLong);
            scaleError = distance((nativeShortMilli + shortSide / 2u) / shortSide, target);
            const auto longError = distance((nativeLongMilli + longSide / 2u) / longSide, target);
            if (sizeError && (scaleError > toleranceMilli || longError > toleranceMilli)) continue;
        }

        int backingRank = 3;
        if (scale == target) backingRank = 0;
        else if (scale == 2000u) backingRank = 1;
        else if (scale == 1000u) backingRank = 2;
        const Rank rank{sizeError != 0, sizeError, scaleError, backingRank, c.displayCount != 1u, c.configIndex};
        if (bestIndex < 0 || rank < bestRank) {
            bestIndex = static_cast<int>(i);
            bestRank = rank;
        }
    }
    return bestIndex;
}

// A stable slot may inherit a fractional dictionary from another boot. Only
// a legacy 2x entry for exactly the same logical dimensions can repair it.
inline int selectLegacyDisplayRepairIndex(const std::vector<DisplayConfigCandidate> &candidates,
                                         uint32_t wide, uint32_t high) {
    const auto [shortPt, longPt] = std::minmax(wide, high);
    if (!validLogicalDisplaySize(shortPt, longPt)) return -1;
    const int index = selectPreferredDisplayCandidateIndex(candidates, 2000u, 1680u, false, shortPt, longPt);
    return index >= 0 && candidates[index].scale == 2.0 ? index : -1;
}

// Keep the old nativeShortPx argument distinct from an explicit capability flag.
template<typename Flag, std::enable_if_t<std::is_same_v<Flag, bool>, int> = 0>
inline int selectPreferredDisplayCandidateIndex(const std::vector<DisplayConfigCandidate> &candidates,
                                                uint32_t targetScaleMilli, Flag allowFractionalScale) {
    return selectPreferredDisplayCandidateIndex(candidates, targetScaleMilli, 1680u, allowFractionalScale);
}

struct DisplayModeCandidate {
    size_t width, height;
    size_t pixelWidth, pixelHeight;
    double refreshRate;
};

inline double validRefreshRate(double hz) {
    return std::isfinite(hz) && hz > 0.0 ? hz : 0.0;
}

struct DisplayScaleTarget {
    uint32_t width = 0u;
    uint32_t height = 0u;
    double refreshRate = 0.0;
    bool explicitOneX = false;
};

inline DisplayScaleTarget computeDisplayScaleTarget(uint32_t scaleMilli, bool landscape, double preferredHz,
                                                    uint32_t shortPt = 0u, uint32_t longPt = 0u) {
    if (!validLogicalDisplaySize(shortPt, longPt)) {
        if (scaleMilli < 1000u || scaleMilli > 4000u) return {};
        shortPt = static_cast<uint32_t>((uint64_t{1680} * 1000u + scaleMilli / 2u) / scaleMilli);
        longPt = static_cast<uint32_t>((uint64_t{2520} * 1000u + scaleMilli / 2u) / scaleMilli);
    }
    if (landscape) std::swap(shortPt, longPt);
    return {shortPt, longPt, validRefreshRate(preferredHz), scaleMilli == 1000u};
}

// Loginwindow and the desktop can have independently saved preferences. A
// passive resume may repair backing only at the desktop's current point size.
inline bool shouldRefreshDesktopBacking(const DisplayAlignState &saved, size_t width, size_t height) {
    if (!saved.hasSaved || !width || !height) return false;
    const auto target = computeDisplayScaleTarget(saved.scaleMilli, width > height, 0.0,
                                                  saved.logicalShortPt, saved.logicalLongPt);
    return target.width == width && target.height == height;
}

inline DisplayScaleTarget computeLockscreenDisplayTarget(const DisplayAlignState &saved, uint32_t rotationDeg,
                                                         uint32_t liveScaleMilli, double preferredHz) {
    const bool landscape = rotationDeg == 90u || rotationDeg == 270u;
    auto target = computeDisplayScaleTarget(computeLockscreenTargetScaleMilli(saved, liveScaleMilli),
                                            landscape, preferredHz, saved.logicalShortPt, saved.logicalLongPt);
    // A live low-resolution mode alone cannot authorize a 1x restore.
    target.explicitOneX = saved.hasSaved && saved.scaleMilli == 1000u;
    return target;
}

// Compare endpoints directly: 120.01 - 120.0 rounds slightly above 0.01.
inline bool refreshRateInBand(double hz, double preferredHz, double minDelta = 0.0) {
    const double band = minDelta + 0.01;
    const double lo = preferredHz - band;
    const double hi = preferredHz + band;
    return hz >= lo && hz <= hi;
}

// The same logical size can have 1x, legacy 2x and native fractional backing.
// Rank backing before refresh rate, preserving the first index on equal rates.
inline int chooseDisplayScaleTarget(const std::vector<DisplayModeCandidate> &modes, const DisplayScaleTarget &target) {
    if (!target.width || !target.height) return -1;
    const auto [shortSide, longSide] = std::minmax(target.width, target.height);
    if (target.explicitOneX && (shortSide != 1680 || longSide != 2520)) return -1;
    const bool landscape = target.width > target.height;
    const bool preset = (shortSide == 840 && longSide == 1260) ||
                        (shortSide == 672 && longSide == 1008) ||
                        (shortSide == 640 && longSide == 960);
    const double preferred = validRefreshRate(target.refreshRate);
    auto tier = [&](const DisplayModeCandidate &mode) {
        if (mode.width != target.width || mode.height != target.height) return 0;
        if (target.explicitOneX) {
            return mode.pixelWidth == target.width && mode.pixelHeight == target.height ? 2 : 0;
        }
        if (preset && mode.pixelWidth == (landscape ? 2520u : 1680u) &&
            mode.pixelHeight == (landscape ? 1680u : 2520u)) return 2;
        if (mode.pixelWidth == target.width * 2 && mode.pixelHeight == target.height * 2) return 1;
        return 0;
    };

    int winningTier = 0;
    double minDelta = std::numeric_limits<double>::infinity();
    for (const auto &mode : modes) {
        const int candidateTier = tier(mode);
        if (!candidateTier || candidateTier < winningTier) continue;
        if (candidateTier > winningTier) {
            winningTier = candidateTier;
            minDelta = std::numeric_limits<double>::infinity();
        }
        const double hz = validRefreshRate(mode.refreshRate);
        if (hz > 0.0 && preferred > 0.0) minDelta = std::min(minDelta, std::fabs(hz - preferred));
    }
    if (!winningTier) return -1;

    // Anchor the closed band to the global minimum so near ties cannot chain.
    int bestIndex = -1;
    double bestHz = 0.0;
    for (size_t i = 0; i < modes.size(); ++i) {
        const auto &mode = modes[i];
        if (tier(mode) != winningTier) continue;
        const double hz = validRefreshRate(mode.refreshRate);
        if (std::isfinite(minDelta) && (hz == 0.0 || !refreshRateInBand(hz, preferred, minDelta))) continue;
        if (bestIndex < 0 || hz > bestHz) {
            bestIndex = static_cast<int>(i);
            bestHz = hz;
        }
    }
    return bestIndex;
}

inline int chooseDisplayScaleTarget(const std::vector<DisplayModeCandidate> &modes,
                                    uint32_t scaleMilli, bool landscape, double preferredHz) {
    return chooseDisplayScaleTarget(modes, computeDisplayScaleTarget(scaleMilli, landscape, preferredHz));
}

inline bool displayModeDimensionsMatch(const DisplayModeCandidate &current, const DisplayModeCandidate &best) {
    return current.width == best.width && current.height == best.height &&
           current.pixelWidth == best.pixelWidth && current.pixelHeight == best.pixelHeight;
}

// The initial preference ranks modes only. Verify the actual winning rate.
inline bool shouldReapplyDisplayMode(const DisplayModeCandidate &current, const DisplayModeCandidate &best,
                                     double /*preferredHz*/ = 0.0) {
    if (!displayModeDimensionsMatch(current, best)) return true;
    if (!validRefreshRate(best.refreshRate)) return false;
    return !validRefreshRate(current.refreshRate) || current.refreshRate < best.refreshRate - 0.5 ||
           current.refreshRate > best.refreshRate + 0.5;
}

enum class DisplayScaleAlignmentResult { AlreadyMatched, AppliedVerified, RetryableFailure, PermanentSkip };

// The initial alignment is free. Notifications and delayed retries share two
// subsequent attempts. Ignore recursive CG notifications during a transaction.
struct DisplayScaleRetryState {
    bool begin() {
        if (busy || retries >= maxRetries) return false;
        busy = true;
        return true;
    }

    uint32_t finish(DisplayScaleAlignmentResult result, bool initial) {
        using Result = DisplayScaleAlignmentResult;
        if (!initial && (result == Result::AppliedVerified || result == Result::RetryableFailure)) ++retries;
        busy = result == Result::RetryableFailure && retries < maxRetries;
        return busy ? (retries == 0u ? 250u : 500u) : 0u;
    }

    void resume() { busy = false; }

private:
    static constexpr uint32_t maxRetries = 2;
    uint32_t retries = 0;
    bool busy = false;
};

// On desktop startup / session resume, if rotation is locked or auto-rotate is disabled,
// reconcile macOS WindowServer back to the persisted desktop angle (covers reboot/session drift).
inline bool shouldReconcileDesktopOnResume(const DisplayAlignState &saved, int liveDisplayDeg) {
    if (!saved.hasSaved || !saved.hasRotation) return false;
    if (!saved.rotationLocked && saved.autoRotateEnable) return false;
    return normalizeDisplayRotationDeg(liveDisplayDeg) !=
           normalizeDisplayRotationDeg(static_cast<int>(saved.rotationDeg));
}

inline bool displayAlignStatesEqual(const DisplayAlignState &a, const DisplayAlignState &b) {
    return a.hasSaved == b.hasSaved &&
           a.hasRotation == b.hasRotation &&
           normalizeDisplayRotationDeg(static_cast<int>(a.rotationDeg)) ==
               normalizeDisplayRotationDeg(static_cast<int>(b.rotationDeg)) &&
           clampDisplayScaleMilli(a.scaleMilli) == clampDisplayScaleMilli(b.scaleMilli) &&
           a.logicalShortPt == b.logicalShortPt && a.logicalLongPt == b.logicalLongPt &&
           a.autoRotateEnable == b.autoRotateEnable &&
           a.rotationLocked == b.rotationLocked &&
           a.dynamicVolumeKeys == b.dynamicVolumeKeys &&
           asciiCaseInsensitiveEqual(a.builtinDisplayUuid, b.builtinDisplayUuid);
}

inline std::string serializeDisplayStateJson(const DisplayAlignState &st) {
    std::string out = "{\n";
    out += "  \"version\": 1,\n";
    out += "  \"hasRotation\": " + std::string(st.hasRotation ? "true" : "false") + ",\n";
    out += "  \"rotationDeg\": " + std::to_string(normalizeDisplayRotationDeg(static_cast<int>(st.rotationDeg))) + ",\n";
    out += "  \"scaleMilli\": " + std::to_string(clampDisplayScaleMilli(st.scaleMilli)) + ",\n";
    out += "  \"logicalShortPt\": " + std::to_string(st.logicalShortPt) + ",\n";
    out += "  \"logicalLongPt\": " + std::to_string(st.logicalLongPt) + ",\n";
    out += "  \"autoRotateEnable\": " + std::string(st.autoRotateEnable ? "true" : "false") + ",\n";
    out += "  \"rotationLocked\": " + std::string(st.rotationLocked ? "true" : "false") + ",\n";
    out += "  \"dynamicVolumeKeys\": " + std::string(st.dynamicVolumeKeys ? "true" : "false");
    if (!st.builtinDisplayUuid.empty()) {
        out += ",\n  \"builtinDisplayUuid\": \"" + json_detail::escape(st.builtinDisplayUuid) + "\"\n";
    } else {
        out += "\n";
    }
    out += "}\n";
    return out;
}

inline void readDisplayLogicalSizeJson(const std::string &json, DisplayAlignState &out) {
    uint64_t shortPt = 0, longPt = 0;
    const bool hasPair = json_detail::findJsonU64(json, "logicalShortPt", shortPt) &&
                         json_detail::findJsonU64(json, "logicalLongPt", longPt) &&
                         shortPt > 0u && shortPt <= UINT32_MAX && longPt > 0u && longPt <= UINT32_MAX;
    out.logicalShortPt = hasPair ? static_cast<uint32_t>(shortPt) : 0u;
    out.logicalLongPt = hasPair ? static_cast<uint32_t>(longPt) : 0u;
}

inline bool readDisplayRotationJson(const std::string &json, const char *key, DisplayAlignState &out) {
    // Older snapshots and daemon status replies always included a real angle.
    bool hasRotation = true;
    if (json.find("\"hasRotation\"") != std::string::npos &&
        !json_detail::findJsonBool(json, "hasRotation", hasRotation)) return false;
    uint64_t rot = 0;
    if (!json_detail::findJsonU64(json, key, rot) && hasRotation) return false;
    out.hasRotation = hasRotation;
    out.rotationDeg = normalizeDisplayRotationDeg(static_cast<int>(rot % 360u));
    return true;
}

inline bool parseDisplayStateJson(const std::string &json, DisplayAlignState &out) {
    out = DisplayAlignState{};
    if (!readDisplayRotationJson(json, "rotationDeg", out)) return false;
    uint64_t sc = 2500u;
    (void)json_detail::findJsonU64(json, "scaleMilli", sc);
    bool autoRot = true, locked = false, dynVol = true;
    (void)json_detail::findJsonBool(json, "autoRotateEnable", autoRot);
    (void)json_detail::findJsonBool(json, "rotationLocked", locked);
    (void)json_detail::findJsonBool(json, "dynamicVolumeKeys", dynVol);
    std::string uuid;
    (void)json_detail::findJsonString(json, "builtinDisplayUuid", uuid);

    out.scaleMilli         = clampDisplayScaleMilli(static_cast<uint32_t>(sc));
    readDisplayLogicalSizeJson(json, out);
    out.autoRotateEnable   = autoRot;
    out.rotationLocked     = locked;
    out.dynamicVolumeKeys  = dynVol;
    out.builtinDisplayUuid = uuid;
    out.hasSaved           = true;
    return true;
}

// -----------------------------------------------------------------------------
// AuthorizationDB Backup Planning (Zero Apple-Framework Dependencies)
// -----------------------------------------------------------------------------
// enableAuthDb() replaces loginwindow:login with OPDUnlockPlugin:pin in
// system.login.console, and restore_authdb.sh rolls system.login.console +
// system.login.screensaver back from pristine backups. Historically NOTHING in
// the shipped install path created those backups, so a first-time
// `opd-unlock-ctl enable-authdb` failed with "Missing backup
// system.login.console.plist" (reproduced on macOS 27.3 / OPD2515, 2026-12).
// These pure helpers decide, from the on-disk backup state and the CURRENT
// authdb blob, whether the caller may snapshot the live rights as the pristine
// restore point. The I/O + plist validation lives in OPDUnlockSystem.h.

// Exact XML <string> element for a mechanism token, e.g.
//   <string>loginwindow:login</string>
// Matching the full element (not the bare token) avoids prefix collisions such
// as "loginwindow:login-extra" or "loginwindow:login,privileged" (the latter is
// a different mechanism and must not count as the stock login mechanism).
inline std::string authDbMechanismElement(const std::string &mechanism) {
    return "<string>" + mechanism + "</string>";
}

inline bool authDbPlistContainsMechanism(const std::string &plistText,
                                         const std::string &mechanism) {
    if (mechanism.empty()) return false;
    return plistText.find(authDbMechanismElement(mechanism)) != std::string::npos;
}

enum class AuthDbBackupAction {
    UseExistingBackup,      // A backup already exists: it is the pristine restore
                            // point and MUST never be overwritten.
    CreateFromCurrent,      // No backup, but the current authdb still carries the
                            // stock login mechanism -> safe to snapshot.
    RefuseAlreadyModified,  // No backup and the stock mechanism is gone (the plugin
                            // is already installed): snapshotting would freeze the
                            // modified DB as the "pristine" restore point.
    InvalidCurrent,         // The current authdb blob is empty/unrecognizable.
};

struct AuthDbBackupPlan {
    AuthDbBackupAction action = AuthDbBackupAction::InvalidCurrent;
    const char *reason = nullptr;
};

// Pure decision for the system.login.console backup. `backupExists` reflects
// the on-disk pristine backup; `currentConsolePlist` is the verbatim output of
// `security authorizationdb read system.login.console`.
inline AuthDbBackupPlan planConsoleBackup(bool backupExists,
                                           const std::string &currentConsolePlist,
                                           const std::string &stockMechanism,
                                           const std::string &pluginMechanism) {
    if (backupExists) {
        return {AuthDbBackupAction::UseExistingBackup, "pristine backup already present"};
    }
    if (currentConsolePlist.empty()) {
        return {AuthDbBackupAction::InvalidCurrent,
                "current system.login.console read returned empty"};
    }
    // Check the plugin token FIRST. In an anomalous config both mechanisms can
    // coexist (e.g. a manual merge left loginwindow:login next to
    // OPDUnlockPlugin:pin); snapshotting then would freeze a plugin-contaminated
    // DB as the "pristine" restore point. Any plugin presence without a backup
    // is therefore a hard refuse, regardless of the stock token.
    if (authDbPlistContainsMechanism(currentConsolePlist, pluginMechanism)) {
        return {AuthDbBackupAction::RefuseAlreadyModified,
                "current authdb already carries the plugin mechanism but no pristine backup exists"};
    }
    if (authDbPlistContainsMechanism(currentConsolePlist, stockMechanism)) {
        return {AuthDbBackupAction::CreateFromCurrent,
                "stock login mechanism present; snapshot current authdb as pristine"};
    }
    return {AuthDbBackupAction::InvalidCurrent,
            "stock login mechanism absent from current authdb"};
}

// -----------------------------------------------------------------------------
// Face Unlock Vault (AES-256-GCM Integrity-Protected Templates) & RAM-Only Session
// -----------------------------------------------------------------------------
constexpr uint32_t kFaceVaultVersion       = 1u;
constexpr uint32_t kFaceMaxTemplates       = 16u;
constexpr uint32_t kFaceEmbedFloats        = 128u;
constexpr size_t   kFaceEmbedBytes         = kFaceEmbedFloats * sizeof(float); // 512 B
constexpr int64_t  kFaceRamDefaultTtlSec   = 24 * 3600;
constexpr uint32_t kFaceMaxConsecutiveFails = 5u;

struct FaceVaultEnvelope {
    uint32_t             version         = kFaceVaultVersion;
    std::string          username;
    bool                 enabled         = false;
    bool                 requireLiveness = true;
    uint32_t             templateCount   = 0u;
    uint8_t              salt[kSaltLen]  = {};
    uint8_t              iv[kIvLen]      = {};
    std::vector<uint8_t> ciphertext;
    uint8_t              tag[kTagLen]    = {};
};

// Derives a hardware-bound AES-256-GCM key for tamper/copy detection of the root-only
// (0600 root:wheel) face_vault.json file. Confidentiality relies on root:wheel 0600 DAC;
// GCM prevents offline template swapping or cross-machine copying.
inline void deriveFaceTemplateKey(const std::string &username,
                                  const std::string &hwUuid,
                                  const uint8_t salt[kSaltLen],
                                  uint8_t outKey[kKeyLen]) {
    std::string material = "opd-face-tpl-v1|" + username + "|" + hwUuid + "|";
    detail::Sha256Ctx ctx;
    detail::sha256Init(ctx);
    detail::sha256Update(ctx, reinterpret_cast<const uint8_t *>(material.data()), material.size());
    detail::sha256Update(ctx, salt, kSaltLen);
    detail::sha256Final(ctx, outKey);
    secureZeroString(material);
}

inline bool encryptFaceTemplates(const std::vector<uint8_t> &rawTemplatesBlob,
                                 uint32_t templateCount,
                                 const std::string &username,
                                 const std::string &hwUuid,
                                 bool enabled,
                                 bool requireLiveness,
                                 const uint8_t salt[kSaltLen],
                                 const uint8_t iv[kIvLen],
                                 FaceVaultEnvelope &outEnv) {
    outEnv = FaceVaultEnvelope{};
    if (username.empty() || hwUuid.empty() || templateCount == 0u ||
        templateCount > kFaceMaxTemplates ||
        rawTemplatesBlob.size() != static_cast<size_t>(templateCount) * kFaceEmbedBytes) {
        return false;
    }
    uint8_t key[kKeyLen];
    deriveFaceTemplateKey(username, hwUuid, salt, key);
    std::string aad = makeVaultAad(username, hwUuid, kFaceVaultVersion, "face_templates");

    outEnv.version         = kFaceVaultVersion;
    outEnv.username        = username;
    outEnv.enabled         = enabled;
    outEnv.requireLiveness = requireLiveness;
    outEnv.templateCount   = templateCount;
    std::memcpy(outEnv.salt, salt, kSaltLen);
    std::memcpy(outEnv.iv, iv, kIvLen);

    const bool ok = aes256GcmEncrypt(
        key, iv,
        reinterpret_cast<const uint8_t *>(aad.data()), aad.size(),
        rawTemplatesBlob.data(), rawTemplatesBlob.size(),
        outEnv.ciphertext, outEnv.tag);
    secureZero(key, sizeof(key));
    return ok;
}

inline bool decryptFaceTemplates(const FaceVaultEnvelope &env,
                                 const std::string &hwUuid,
                                 std::vector<uint8_t> &outBlob) {
    outBlob.clear();
    if (env.version != kFaceVaultVersion || env.username.empty() || hwUuid.empty() ||
        env.templateCount == 0u || env.templateCount > kFaceMaxTemplates ||
        env.ciphertext.size() != static_cast<size_t>(env.templateCount) * kFaceEmbedBytes) {
        return false;
    }
    uint8_t key[kKeyLen];
    deriveFaceTemplateKey(env.username, hwUuid, env.salt, key);
    std::string aad = makeVaultAad(env.username, hwUuid, env.version, "face_templates");

    const bool ok = aes256GcmDecrypt(
        key, env.iv,
        reinterpret_cast<const uint8_t *>(aad.data()), aad.size(),
        env.ciphertext.data(), env.ciphertext.size(),
        env.tag, outBlob);
    secureZero(key, sizeof(key));
    if (!ok || outBlob.size() != static_cast<size_t>(env.templateCount) * kFaceEmbedBytes) {
        if (!outBlob.empty()) secureZero(outBlob.data(), outBlob.size());
        outBlob.clear();
        return false;
    }
    return true;
}

inline std::string serializeFaceVaultJson(const FaceVaultEnvelope &v) {
    std::string out = "{\n";
    out += "  \"version\": " + std::to_string(v.version) + ",\n";
    out += "  \"username\": \"" + json_detail::escape(v.username) + "\",\n";
    out += "  \"enabled\": " + std::string(v.enabled ? "true" : "false") + ",\n";
    out += "  \"requireLiveness\": " + std::string(v.requireLiveness ? "true" : "false") + ",\n";
    out += "  \"templateCount\": " + std::to_string(v.templateCount) + ",\n";
    out += "  \"salt\": \"" + toHex(v.salt, kSaltLen) + "\",\n";
    out += "  \"iv\": \"" + toHex(v.iv, kIvLen) + "\",\n";
    out += "  \"ciphertext\": \"" + toHex(v.ciphertext.data(), v.ciphertext.size()) + "\",\n";
    out += "  \"tag\": \"" + toHex(v.tag, kTagLen) + "\"\n";
    out += "}\n";
    return out;
}

inline bool parseFaceVaultJson(const std::string &json, FaceVaultEnvelope &out) {
    out = FaceVaultEnvelope{};
    uint64_t ver = 0, cnt = 0;
    bool en = false, live = true;
    if (!json_detail::findJsonU64(json, "version", ver) || ver != kFaceVaultVersion) return false;
    if (!json_detail::findJsonString(json, "username", out.username) || out.username.empty()) return false;
    if (!json_detail::findJsonBool(json, "enabled", en)) return false;
    (void)json_detail::findJsonBool(json, "requireLiveness", live);
    if (!json_detail::findJsonU64(json, "templateCount", cnt) || cnt == 0u || cnt > kFaceMaxTemplates) return false;

    std::string saltHex, ivHex, ctHex, tagHex;
    if (!json_detail::findJsonString(json, "salt", saltHex) ||
        !json_detail::findJsonString(json, "iv", ivHex) ||
        !json_detail::findJsonString(json, "ciphertext", ctHex) ||
        !json_detail::findJsonString(json, "tag", tagHex)) {
        return false;
    }
    std::vector<uint8_t> saltB, ivB, ctB, tagB;
    if (!fromHex(saltHex, saltB) || saltB.size() != kSaltLen) return false;
    if (!fromHex(ivHex, ivB)     || ivB.size()   != kIvLen)   return false;
    if (!fromHex(ctHex, ctB)     || ctB.size()   != static_cast<size_t>(cnt) * kFaceEmbedBytes) return false;
    if (!fromHex(tagHex, tagB)   || tagB.size()  != kTagLen)  return false;

    out.version         = static_cast<uint32_t>(ver);
    out.enabled         = en;
    out.requireLiveness = live;
    out.templateCount   = static_cast<uint32_t>(cnt);
    std::memcpy(out.salt, saltB.data(), kSaltLen);
    std::memcpy(out.iv, ivB.data(), kIvLen);
    out.ciphertext = std::move(ctB);
    std::memcpy(out.tag, tagB.data(), kTagLen);
    return true;
}

// RAM-only session secret for Face Unlock (never persisted to disk).
// Enforces iOS/Android security model: cold boot always requires PIN/password;
// face unlock is armed only after an authenticated PIN/pattern/password unlock,
// and disarms automatically on TTL expiry, clock rollback, or consecutive failures.
class RamFaceSession {
public:
    ~RamFaceSession() { disarm(); }

    void arm(const std::string &username, const std::string &password, int64_t nowEpoch) {
        disarm();
        if (username.empty() || password.empty()) return;
        username_         = username;
        password_         = password;
        armedAtEpoch_     = nowEpoch;
        consecutiveFails_ = 0u;
        armed_            = true;
    }

    void disarm() {
        secureZeroString(password_);
        username_.clear();
        armedAtEpoch_     = 0;
        consecutiveFails_ = 0u;
        armed_            = false;
    }

    bool isArmed(const std::string &expectedUser, int64_t nowEpoch,
                 int64_t ttlSec = kFaceRamDefaultTtlSec) {
        if (!armed_ || password_.empty() || username_ != expectedUser) return false;
        if (consecutiveFails_ >= kFaceMaxConsecutiveFails) {
            disarm();
            return false;
        }
        // Clock rollback or expiry invalidates the RAM session safely.
        if (nowEpoch < armedAtEpoch_ || (nowEpoch - armedAtEpoch_) >= ttlSec) {
            disarm();
            return false;
        }
        return true;
    }

    bool copyPasswordIfArmed(const std::string &expectedUser, int64_t nowEpoch,
                             std::string &outPassword,
                             int64_t ttlSec = kFaceRamDefaultTtlSec) {
        secureZeroString(outPassword);
        if (!isArmed(expectedUser, nowEpoch, ttlSec)) return false;
        outPassword = password_;
        return true;
    }

    void recordFaceSuccess(int64_t nowEpoch) {
        if (!armed_) return;
        consecutiveFails_ = 0u;
        if (nowEpoch > armedAtEpoch_) armedAtEpoch_ = nowEpoch;
    }

    // Returns true if session was disarmed due to reaching max consecutive failures.
    bool recordFaceFailure() {
        if (!armed_) return true;
        consecutiveFails_++;
        if (consecutiveFails_ >= kFaceMaxConsecutiveFails) {
            disarm();
            return true;
        }
        return false;
    }

    uint32_t consecutiveFails() const { return consecutiveFails_; }

private:
    std::string username_;
    std::string password_;
    int64_t     armedAtEpoch_     = 0;
    uint32_t    consecutiveFails_ = 0u;
    bool        armed_            = false;
};

// Authorization gate for `set_face_prefs`:
//   - root is always allowed.
//   - Security-hardening actions (disabling face unlock or enabling liveness) may be performed
//     by controlCentre without re-entering the password.
//   - Security-weakening or arming actions (enabling face unlock or disabling anti-spoofing
//     liveness) ALWAYS require verified macOS password authentication.
inline bool mayMutateFacePrefs(PeerRights may,
                               bool wantsEnableFace,
                               bool wantsDisableLiveness,
                               bool passwordVerified) {
    if (may.root) return true;
    if (!may.controlCentre) return false;
    if (wantsEnableFace || wantsDisableLiveness) return passwordVerified;
    return true;
}

// Ephemeral lockscreen-side hold state after Face Unlock succeeds while waiting for the
// iOS-style upward swipe gesture to dismiss the lockscreen.
// Guarantees:
//   - Automatically expires & zeroes secret after kPendingFaceSwipeTimeoutMs (30 s).
//   - Immediately zeroes secret on display sleep, PIN/Pattern fallback, or teardown.
constexpr uint64_t kPendingFaceSwipeTimeoutMs = 30000ULL;

class PendingFaceUnlockHold {
public:
    ~PendingFaceUnlockHold() { clear(); }

    void arm(const std::string &username, std::string &&password, uint64_t nowMs) {
        clear();
        if (username.empty() || password.empty()) {
            secureZeroString(password);
            return;
        }
        username_   = username;
        password_   = password;
        secureZeroString(password);
        verifiedMs_ = nowMs;
        armed_      = true;
    }

    void clear() {
        secureZeroString(password_);
        username_.clear();
        verifiedMs_ = 0ULL;
        armed_      = false;
    }

    bool isArmed() const { return armed_; }

    bool isValid(uint64_t nowMs, uint64_t timeoutMs = kPendingFaceSwipeTimeoutMs) const {
        if (!armed_ || username_.empty() || password_.empty()) return false;
        if (nowMs < verifiedMs_) return false;
        return (nowMs - verifiedMs_) < timeoutMs;
    }

    // Consumes and clears the held credentials if still within timeout.
    // Copies before clear() so libc++ SSO inline buffers in password_ are always overwritten.
    bool consume(uint64_t nowMs, std::string &outUser, std::string &outPass,
                 uint64_t timeoutMs = kPendingFaceSwipeTimeoutMs) {
        outUser.clear();
        secureZeroString(outPass);
        if (!isValid(nowMs, timeoutMs)) {
            clear();
            return false;
        }
        outUser = username_;
        outPass = password_;
        clear();
        return true;
    }

private:
    std::string username_;
    std::string password_;
    uint64_t    verifiedMs_ = 0ULL;
    bool        armed_      = false;
};

// -----------------------------------------------------------------------------
// Pinned open-source MNN face model manifest (shared between root opd-unlockd
// and Gate C host tests; root daemon ONLY installs files matching these exact
// filenames, byte lengths, and SHA-256 digests).
// -----------------------------------------------------------------------------
struct FaceModelSpec {
    const char *filename;
    uint64_t    expectedSize;
    const char *expectedSha256Hex;
};

constexpr size_t kFaceModelCount = 3u;
constexpr FaceModelSpec kFaceModelSpecs[kFaceModelCount] = {
    {
        "yunet.mnn",
        126792ULL,
        "5a8b582e9e8deaa8714e28deb5116d70e4d82163fe25ebe5647a6fb7e040f0a1",
    },
    {
        "sface.mnn",
        19325192ULL,
        "0189095e3ec4b75bd6d091c721d3717ac89339a10a3a7f8c17d710cd453c5f8c",
    },
    {
        "minifasnet.mnn",
        902684ULL,
        "b8ce433c374fd8eb541901b64c53bfd61907b3934d1824de7621309bd37891cf",
    },
};

inline bool hexToSha256Bytes(const char *hex, uint8_t out[32]) {
    if (!hex || std::strlen(hex) != 64u) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < 32u; ++i) {
        int hi = nib(hex[2u * i]);
        int lo = nib(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

inline bool faceModelDigestMatches(const FaceModelSpec &spec,
                                   uint64_t actualSize,
                                   const uint8_t actualSha256[32]) {
    if (actualSize != spec.expectedSize) return false;
    uint8_t expected[32] = {};
    if (!hexToSha256Bytes(spec.expectedSha256Hex, expected)) return false;
    return constantTimeEqual(actualSha256, expected, 32u);
}

inline bool isSafeFaceModelStagingDir(const std::string &dir) {
    if (dir.empty() || dir.size() > 512u || dir[0] != '/') return false;
    for (char c : dir) {
        if (c == '\0' || c == '\n' || c == '\r') return false;
    }
    // Reject any "." or ".." path component.
    size_t i = 0;
    while (i < dir.size()) {
        while (i < dir.size() && dir[i] == '/') ++i;
        if (i >= dir.size()) break;
        size_t start = i;
        while (i < dir.size() && dir[i] != '/') ++i;
        size_t len = i - start;
        if ((len == 1u && dir[start] == '.') ||
            (len == 2u && dir[start] == '.' && dir[start + 1u] == '.')) {
            return false;
        }
    }
    return true;
}

} // namespace opd_unlock
