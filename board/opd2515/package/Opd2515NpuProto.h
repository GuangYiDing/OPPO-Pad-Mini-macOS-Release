// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8845P User PD wire format, shared by the UC and Gate C.
// See OPPO dsp-kernel/dsp/fastrpc.c: fastrpc_init_create_process,
// fastrpc_get_args, fastrpc_invoke_send, fastrpc_release_current_dsp_process.
#pragma once
#include "Opd2515NpuAbi.h"
#include "Opd2515CdspRpc.h"

namespace opd_npu {
using opd2515_cdsp::RpcMessage;
using opd2515_cdsp::put64;
using opd2515_rproc::rdLe32;
using opd2515_rproc::wrLe32;

enum Lane : unsigned { Foreground, Listener, Lifecycle, LaneCount };
inline bool graphCall(Lane lane, uint32_t sc) {
    const uint32_t method = (sc >> 24) & 0x1fu; // dsp/opd_npu_ops.h EXEC_GRAPH, dsp/graph_job.h GRAPH_JOB
    return lane == Foreground && (method == 10u || method == 15u);
}

constexpr uint32_t kControlPage = 4096;
constexpr uint32_t kShellAttr = 1u << 3; // FASTRPC_MODE_UNSIGNED_MODULE, not a privileged PD
constexpr uint32_t kCreateSc = 0x07040000u;
constexpr uint32_t kReleaseSc = 0x01010000u;
constexpr unsigned kMaxTimeoutMs = 30000;
static_assert(sizeof(OpdNpuInvokeIn) == 152 && sizeof(OpdNpuResult) == 16, "IOKit ABI");
static_assert(sizeof(OpdNpuInfo) == 72, "IOKit info ABI");

inline uint32_t argCount(uint32_t sc) {
    return ((sc >> 16) & 255u) + ((sc >> 8) & 255u);
}

inline bool expiredBeforeSend(uint64_t deadline, uint64_t now) {
    return deadline && now >= deadline;
}

inline const OpdNpuArg &invokeArg(const OpdNpuInvokeIn &in, unsigned i, const OpdNpuArg *tail) {
    return i == OPD_NPU_MAX_ARGS ? *tail : in.args[i];
}

inline bool validInvoke(const OpdNpuInvokeIn &in, const OpdNpuArg *tail = nullptr) {
    // Reject fds/handles and attribute bits. Only the driver may use init or
    // DSP-utilities handles. Listener requests cannot borrow a foreground slot.
    if ((in.sc & 0xe00000ffu) || in.handle == 1 || in.handle == 2 ||
        in.listener > 1) return false;
    if (tail) {
        if (in.listener || (in.sc >> 24) != 15 || argCount(in.sc) != OPD_NPU_MAX_ARGS + 1 ||
            ((in.sc >> 8) & 255u) < 2 || tail->bytes != 16 ||
            (in.scratchMask & (1u << OPD_NPU_MAX_ARGS))) return false;
    } else if (argCount(in.sc) > OPD_NPU_MAX_ARGS) return false;
    const uint32_t inputs = (1u << ((in.sc >> 16) & 255u)) - 1u;
    const uint32_t outputs = ((1u << argCount(in.sc)) - 1u) & ~inputs;
    if ((in.constantMask & ~inputs) || (in.scratchMask & ~outputs) ||
        (in.listener && (in.constantMask || in.scratchMask))) return false;
    const uint32_t method = in.sc >> 24;
    if (in.listener) {
        if (in.timeoutMs != 0 || !((in.handle == 3 && (method == 3 || method == 4)) ||
                                    (in.handle == 7 && (method == 5 || method == 6)))) return false;
    } else if (!in.timeoutMs || in.timeoutMs > kMaxTimeoutMs || in.handle == 3 || in.handle == 7) {
        return false;
    }
    for (unsigned i = 0; i < argCount(in.sc); ++i) {
        const auto &arg = invokeArg(in, i, tail);
        if (!arg.bytes) continue;
        if ((arg.offset & 127u) || arg.offset >= OPD_NPU_ARENA_BYTES ||
            arg.bytes > OPD_NPU_ARENA_BYTES - arg.offset) return false;
    }
    return true;
}

inline bool needsSync(const OpdNpuInvokeIn &in, unsigned index, bool after) {
    uint32_t bit = 1u << index;
    if ((in.constantMask | in.scratchMask) & bit) return false;
    return !after || index >= ((in.sc >> 16) & 255u);
}

inline bool shellHeader(const uint8_t *p, uint32_t n) {
    // Qualcomm shell ELF32: little-endian EM_HEXAGON with a complete PHDR table.
    if (n < 52 || n > OPD_NPU_MAX_SHELL || memcmp(p, "\177ELF\1\1\1", 7) ||
        (opd2515_rproc::rdLe16(p + 16) != 2 && opd2515_rproc::rdLe16(p + 16) != 3) ||
        opd2515_rproc::rdLe16(p + 18) != 164 || opd2515_rproc::rdLe16(p + 42) != 32)
        return false;
    const uint32_t phoff = rdLe32(p + 28);
    const uint32_t phnum = opd2515_rproc::rdLe16(p + 44);
    return phnum && phoff >= 52 && phoff <= n && phnum <= (n - phoff) / 32u;
}

inline uint64_t context(Lane lane, uint64_t seq) {
    // IDR 1 is in use by the Root PD capability query. User PD selector = 1.
    return (seq << 16) | ((static_cast<uint64_t>(lane) + 2u) << 6) | 1u;
}

inline unsigned replyLane(uint64_t ctx) {
    const unsigned idr = static_cast<unsigned>((ctx >> 6) & 1023u);
    return idr >= 2 && idr < 2 + LaneCount ? idr - 2 : static_cast<unsigned>(LaneCount);
}

inline void arg(uint8_t *page, unsigned n, unsigned i, uint64_t addr, uint32_t length) {
    // SMQ: consecutive remote_buf[n], invoke_buf[n], phy_page[n]. Each
    // range is contiguous in the IOMMU even when its physical pages are not.
    put64(page + 16u * i, length ? addr : 0);
    put64(page + 16u * i + 8, length);
    wrLe32(page + 16u * n + 8u * i, length ? 1 : 0);
    wrLe32(page + 16u * n + 8u * i + 4, i);
    if (!length) return;
    const uint64_t offset = addr & (kControlPage - 1u);
    const uint64_t span = (offset + length + kControlPage - 1u) & ~uint64_t(kControlPage - 1u);
    put64(page + 24u * n + i * 16u, addr - offset);
    put64(page + 24u * n + i * 16u + 8, span);
}

inline RpcMessage packInvoke(uint8_t *page, uint64_t control, uint64_t arena,
                             uint32_t cid, uint64_t seq, const OpdNpuInvokeIn &in,
                             const OpdNpuArg *tail = nullptr) {
    const unsigned n = argCount(in.sc);
    memset(page, 0, kControlPage);
    for (unsigned i = 0; i < n; ++i) {
        const auto &a = invokeArg(in, i, tail);
        arg(page, n, i, arena + a.offset, a.bytes);
    }
    const Lane lane = in.listener ? Listener : Foreground;
    return {cid, 2001u + lane, context(lane, seq), in.handle, in.sc, control, kControlPage};
}

// Driver-owned inline values are aligned to 128 bytes after the metadata,
// fd list, CRC list, poll word and performance counters. Never expose host VAs.
inline RpcMessage packCreate(uint8_t *page, uint64_t control, uint64_t shell, uint32_t size,
                             uint64_t heap, uint32_t heapBytes, uint32_t cid, uint64_t seq) {
    constexpr uint32_t header = 768, name = 896, pages = 1024;
    static const char comm[] = "opd-npu";
    memset(page, 0, kControlPage);
    wrLe32(page + header, cid);
    wrLe32(page + header + 4, sizeof(comm));
    wrLe32(page + header + 8, size);
    wrLe32(page + header + 12, 1); // pageslen
    wrLe32(page + header + 16, kShellAttr);
    memcpy(page + name, comm, sizeof(comm));
    put64(page + pages, heap);
    put64(page + pages + 8, heapBytes);
    arg(page, 4, 0, control + header, 24);
    arg(page, 4, 1, control + name, sizeof(comm));
    arg(page, 4, 2, shell, size);
    arg(page, 4, 3, control + pages, 16);
    return {0, 2001, context(Lifecycle, seq), 1, kCreateSc, control, kControlPage};
}

inline RpcMessage packRelease(uint8_t *page, uint64_t control, uint32_t cid, uint64_t seq) {
    memset(page, 0, kControlPage);
    wrLe32(page + 640, cid);
    arg(page, 1, 0, control + 640, 4);
    // OPPO fastrpc_release_current_dsp_process uses KERNEL_MSG_WITH_NONZERO_PID.
    return {cid, 2001, context(Lifecycle, seq), 1, kReleaseSc, control, kControlPage};
}

} // namespace opd_npu
