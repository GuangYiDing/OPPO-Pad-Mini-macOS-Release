// SPDX-License-Identifier: BSD-2-Clause-Patent
// AlorP compute-cb@1, qcom,dsp-iova-format=1. Wire ABI: OPPO dsp-kernel
// fastrpc_get_args(), fastrpc_init_attach() and fastrpc_get_info_from_dsp().
#pragma once
#include "Opd2515RprocProto.h"

namespace opd2515_cdsp {

using opd2515_rproc::rdLe32;
using opd2515_rproc::wrLe32;
constexpr uint32_t kStream = 0x0c01, kActlr = 0x303;
constexpr uint32_t kIova = 0x10000000, kPage = 4096;
constexpr uint64_t kDspAddr = (1ULL << 56) | kIova; // session ID 1, not the SMMU stream ID

// A retained stream match alone is not enough after a power transition.
template<class Read>
bool rootContext(uint64_t root, uint32_t bank, Read read) {
    return read(4) == kActlr && (read(0x10) & 0x38007u) == (2u | (7u << 15)) &&
           read(0x20) == static_cast<uint32_t>(root) && read(0x24) == ((root >> 32) | (bank << 16)) &&
           read(0x30) == 0x803520u && read(0x38) == 0xf404ff44u && read(0x3c) == 0;
}

inline bool matchesStream(uint32_t smr) {
    return (smr >> 31) && !((smr ^ kStream) & ~(smr >> 16) & 0x7fffu);
}

// Single native 16 KiB allocation. L1/L2/L3 are never mapped into the DSP.
inline bool mapRpcPage(uint64_t *tables, uint64_t pa) {
    if (!pa || (pa & (kPage - 1u)) || pa > (1ULL << 40) - 4 * kPage) return false;
    memset(tables, 0, 3 * kPage);
    tables[kIova >> 30] = (pa + kPage) | 3u;
    tables[512 + ((kIova >> 21) & 511u)] = (pa + 2 * kPage) | 3u;
    // AF, nG, inner shareable, unprivileged RW, coherent WB, UXN/PXN.
    const uint64_t attrs = (3ULL << 53) | (1u << 11) | (1u << 10) | (3u << 8) | (1u << 6) | (1u << 2) | 3u;
    tables[1024 + ((kIova >> 12) & 511u)] = (pa + 3 * kPage) | attrs;
    return true;
}

struct RpcMessage {
    uint32_t pid, tid;
    uint64_t ctx;
    uint32_t handle, sc;
    uint64_t addr, size;
};
static_assert(sizeof(RpcMessage) == 40, "fastrpc_msg wire size");

enum class Method { Attach, Capabilities };
constexpr unsigned kAttrCount = 255; // attribute 0 (domain support) is local
constexpr unsigned kAlignment = 128;
// Two args at most, followed by fdlist, crclist, poll word, and 12 performance counters.
constexpr unsigned kMeta = 2 * (16 + 8 + 16) + 16 * 8 + 64 * 4 + 4 + 12 * 8;
constexpr unsigned kInput = (kMeta + kAlignment - 1) & ~(kAlignment - 1);
constexpr unsigned kOutput = kInput + kAlignment;
static_assert(kOutput + kAttrCount * 4 <= kPage, "FastRPC control page overflow");

inline void put64(uint8_t *p, uint64_t value) {
    wrLe32(p, static_cast<uint32_t>(value));
    wrLe32(p + 4, static_cast<uint32_t>(value >> 32));
}

inline RpcMessage pack(uint8_t *page, Method method, uint32_t job) {
    const bool query = method == Method::Capabilities;
    const unsigned n = query ? 2 : 1;
    memset(page, 0, kPage);
    for (unsigned i = 0; i < n; ++i) {
        // Only the in-page offset of PV is needed. Never send a kernel pointer.
        put64(page + 16 * i, kDspAddr + (i ? kOutput : kInput));
        put64(page + 16 * i + 8, i ? kAttrCount * 4 : 4);
        wrLe32(page + 16 * n + 8 * i, 1);
        wrLe32(page + 16 * n + 8 * i + 4, i);
        put64(page + 24 * n + 16 * i, kDspAddr);
        put64(page + 24 * n + 16 * i + 8, kPage);
    }
    wrLe32(page + kInput, query ? kAttrCount : 1u); // root listener client ID 1
    const uint64_t ctx = (static_cast<uint64_t>(job) << 16) | (1u << 6); // IDR 1, Root PD selector 0
    return {0, 1001, ctx, query ? 2u : 1u, query ? 0x10100u : 0x10000u, kDspAddr, kPage};
}

enum class Reply { Complete, Size, Context, Version, Early, Flags };

inline Reply decode(const uint8_t *data, uint32_t len, uint64_t ctx, int32_t &result) {
    if (len != 12 && len != 16 && len != 24) return Reply::Size;
    const uint64_t echoed = rdLe32(data) | (static_cast<uint64_t>(rdLe32(data + 4)) << 32);
    if (echoed != ctx) return Reply::Context;
    if (len == 24) {
        if (rdLe32(data + 20) != 2) return Reply::Version;
        const uint32_t flags = rdLe32(data + 12);
        if (flags == 1 || flags == 2) return Reply::Early;
        if (flags != 0 && flags != 3) return Reply::Flags;
    }
    result = static_cast<int32_t>(rdLe32(data + 8));
    return Reply::Complete;
}

// Qualcomm remote.h: remote_dsp_attributes, starting at UNSIGNED_PD_SUPPORT.
struct Caps {
    uint32_t hvx64, hvx128, page, count, arch, depth, spatial, unsignedPd;
    bool valid() const { return arch != 0 && arch != UINT32_MAX; }
    // Only publish the compute service for the V81 module built for this board.
    bool supportsV81() const { return (arch & 0xffu) == 0x81 && unsignedPd == 1 && hvx128; }
};
inline Caps capabilities(const uint8_t *page) {
    const auto attr = [page](unsigned id) { return rdLe32(page + kOutput + 4 * (id - 1)); };
    return {attr(2), attr(3), attr(4), attr(5), attr(6), attr(7), attr(8), attr(1)};
}

} // namespace opd2515_cdsp
