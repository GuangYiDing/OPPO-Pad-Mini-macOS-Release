// SPDX-License-Identifier: BSD-2-Clause-Patent
// HWX identity for the 26C5035r TextRecognition models. Hash the actual
// code, constants, typed interface and source note against a trusted local
// compilation. Never authorize execution by model name, shape or MLDB tag.
#pragma once
#include "Opd2515AneCompiled.h"
#include <stddef.h>
#if defined(KERNEL)
#include <IOKit/IOLib.h>
#include <libkern/crypto/sha2.h>
#else
#include <CommonCrypto/CommonDigest.h>
#include <stdlib.h>
#endif

namespace opd_ane {
namespace hwx {
struct Digest {
    static constexpr size_t Chunk = 16384;
#if defined(KERNEL)
    struct Storage { SHA256_CTX ctx; uint8_t data[Chunk]; };
    Storage *state = static_cast<Storage *>(IOMallocData(sizeof(Storage)));
    void *scratch = state ? state->data : nullptr;
    Digest() { if (state) SHA256_Init(&state->ctx); }
    ~Digest() { if (state) IOFreeData(state, sizeof(Storage)); }
    void update(const void *p, size_t n) { SHA256_Update(&state->ctx, p, n); }
    void finish(uint8_t *out) { SHA256_Final(out, &state->ctx); }
#else
    CC_SHA256_CTX ctx;
    void *scratch = malloc(Chunk);
    Digest() { CC_SHA256_Init(&ctx); }
    ~Digest() { free(scratch); }
    void update(const void *p, size_t n) { CC_SHA256_Update(&ctx, p, (CC_LONG)n); }
    void finish(uint8_t *out) { CC_SHA256_Final(out, &ctx); }
#endif
    Digest(const Digest &) = delete;
    Digest &operator=(const Digest &) = delete;
};
inline uint64_t word(const void *address) {
    uint64_t value;
    __builtin_memcpy(&value, address, sizeof(value));
    return value;
}
} // namespace hwx

// Read is restricted to the synchronous caller's declared program range.
// Only the identity is forwarded across the private worker ABI, not the file.
template<class Read>
__attribute__((noinline)) bool nativeIdentity(uint64_t bytes, NativeIdentity &out, Read read) {
    out = {};
    uint32_t h[8];
    if (bytes < sizeof(h) || bytes > NativeMaxProgram || !read(0, h, sizeof(h)) ||
        h[0] != 0xbeefface || h[1] != 128 || h[3] != 2 || !h[4] || h[4] > 4096 ||
        h[5] > bytes - sizeof(h) || h[5] > (2u << 20)) return false;
    hwx::Digest hash;
    if (!hash.scratch) return false;
    // LC_IDENT contains the compiler's absolute output path. Its variable
    // size also shifts the file offsets of LC_SYMTAB and sizeofcmds.
    const uint64_t end = sizeof(h) + h[5];
    h[5] = 0;
    hash.update(h, sizeof(h));
    auto absorb = [&](uint64_t at, uint64_t n) {
        if (at > bytes || n > bytes - at) return false;
        while (n) {
            size_t take = n > hwx::Digest::Chunk ? hwx::Digest::Chunk : size_t(n);
            if (!read(at, hash.scratch, take)) return false;
            hash.update(hash.scratch, take);
            at += take;
            n -= take;
        }
        return true;
    };
    uint64_t at = sizeof(h), last = end, firstData = bytes;
    bool ident = false, symbols = false;
    uint64_t relocationStart = bytes, relocationEnd = 0;
    for (uint32_t i = 0; i < h[4]; ++i) {
        uint32_t cmd[2];
        if (end - at < 8 || !read(at, cmd, 8)) return false;
        const uint32_t size = cmd[1];
        if (size < 8 || (size & 7) || size > end - at) return false;
        if (cmd[0] == 8) {
            if (ident) return false;
            ident = true;
        } else if (cmd[0] == 2) {
            uint32_t table[4];
            if (symbols || size != 24 || !read(at + 8, table, sizeof(table))) return false;
            const uint64_t n = uint64_t(table[1]) * 16;
            if (table[0] != end || uint64_t(table[0]) + n != table[2] ||
                uint64_t(table[2]) + table[3] > relocationStart ||
                uint64_t(table[2]) + table[3] > firstData) return false;
            hash.update(&table[1], 4);
            hash.update(&table[3], 4);
            if (!absorb(table[0], n + table[3])) return false;
            symbols = true;
        } else if (cmd[0] == 0x19) {
            // Read fileoff/filesize once, and hash the same snapshot used
            // to delimit the file-backed data. No overlapping segments.
            uint8_t segment[64];
            if (size < 72 || !read(at + 8, segment, sizeof(segment))) return false;
            hash.update(cmd, 8);
            hash.update(segment, sizeof(segment));
            uint32_t sections;
            __builtin_memcpy(&sections, segment + 56, 4);
            if (72 + uint64_t(sections) * 80 != size) return false;
            // section_64.reloff moves with LC_IDENT too. Bind the actual
            // relocations, using a relative offset into the post-command area.
            for (uint32_t j = 0; j < sections; ++j) {
                uint32_t section[20];
                if (!read(at + 72 + j * 80, section, sizeof(section))) return false;
                if (section[15]) {
                    const uint64_t start = section[14], length = uint64_t(section[15]) * 8;
                    if (start < end || start < relocationEnd || length > bytes || start > bytes - length)
                        return false;
                    if (!relocationEnd) relocationStart = start;
                    relocationEnd = start + length;
                    section[14] -= uint32_t(end);
                    hash.update(section, sizeof(section));
                    if (!absorb(start, length)) return false;
                } else hash.update(section, sizeof(section));
            }
            uint64_t off = hwx::word(segment + 32), len = hwx::word(segment + 40);
            if (len) {
                if (symbols || off < last || !absorb(off, len)) return false;
                if (firstData == bytes) firstData = off;
                last = off + len;
            }
        } else {
            hash.update(cmd, 8);
            if (!absorb(at + 8, size - 8)) return false;
        }
        at += size;
    }
    if (at != end || !symbols || !ident || firstData == bytes || relocationEnd > firstData || last != bytes) return false;
    out.subtype = h[2];
    hash.finish(out.digest);
    return true;
}
} // namespace opd_ane
