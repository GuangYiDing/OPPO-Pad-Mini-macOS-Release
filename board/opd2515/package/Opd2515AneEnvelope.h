// SPDX-License-Identifier: BSD-2-Clause-Patent
// ANEServices 10.203 (26C5035r). The two synchronous ProgramCreate calls
// have a 32-byte inline envelope and *no* inline reply. All pointers remain
// in the calling task. The worker sees only a kernel-built NativeCreate.
#pragma once
#include "Opd2515AneCompiled.h"
#include "Opd2515AneProto.h"
#include <stddef.h>

namespace opd_ane {

constexpr uint64_t NativeArgumentBytes = 0xd88;

inline bool nativeSpan(uint64_t at, uint64_t bytes) {
    return at && bytes && bytes <= UINT64_MAX - at;
}

inline bool nativeDisjoint(uint64_t a, uint64_t na, uint64_t b, uint64_t nb) {
    // Called only for two ranges validated by nativeSpan.
    return a + na <= b || b + nb <= a;
}

// The private XPC worker retains its original inline methods 0–6.
// Only the native provider recognizes a pointer-bearing control envelope.
inline bool permittedCall(bool provider, uint32_t type, bool trustedControl,
                          uint32_t selector, bool asynchronous) {
    if (!provider) return selector <= 6;
    if (type == NativeControl) return trustedControl && !asynchronous && selector <= 7;
    return selector <= 6 && selector != 3 && (selector != 2 || asynchronous);
}

// aned caches the controller on first use, even when a launch event has
// not yet installed the provider. Only its synchronous, stateless device
// methods are available then. No handle, task address or graph is accepted.
inline bool earlyControl(bool trusted, uint32_t selector, const void *input, size_t in,
                         void *output, size_t out) {
    if (!trusted) return false;
    if (selector == 1) return !in && !out;
    if (selector == 7 && !in && out == 128 && output) {
        __builtin_memset(output, 0, out);
        return true;
    }
    if (selector != 0 || in != 136 || out != 136 || !input || !output ||
        u64(static_cast<const uint8_t *>(input))) return false;
    __builtin_memmove(output, input, in);
    static_cast<uint8_t *>(output)[0x1c] = 1;
    return true;
}

inline bool validTableLength(uint64_t bytes) {
    return bytes == NativeExtraBytes || bytes == SequenceExtraBytes || bytes == CJExtraBytes;
}

inline bool nativeMetadataTransfer(const OpdAneTransferIn &in) {
    return in.op == NativeInstallMetadata && in.reqId && !in.surfaceId &&
           validTableLength(in.len) && nativeSpan(in.userVa, in.len);
}

// The stock consumer creates strings from these arrays and iterates over
// both per-procedure lists. Validate bounds on the private copy, not on
// the provider's mutable memory.
inline bool validNativeMetadata(const uint8_t *table, uint64_t bytes = NativeExtraBytes) {
    if (!table || !validTableLength(bytes)) return false;
    const auto name = [](const uint8_t *s) {
        if (!s[0]) return false;
        for (unsigned i = 1; i < 512; ++i) if (!s[i]) return true;
        return false;
    };
    const bool sequence = bytes == SequenceExtraBytes;
    const unsigned count = sequence ? SequenceProcedures : bytes == CJExtraBytes ? CJProcedures : 1;
    const unsigned ni = sequence ? 2 : 1, no = count == 1 ? 7 : 1;
    const uint8_t *outputs = table + 660 * ni * count;
    const uint8_t *proc = outputs + 660 * no * count;
    for (unsigned i = 0; i < ni * count; ++i)
        if (!name(table + 44 * ni * count + 512 * i)) return false;
    for (unsigned i = 0; i < no * count; ++i)
        if (!name(outputs + 44 * no * count + 512 * i)) return false;
    for (unsigned i = 0; i < count; ++i, proc += 2880) {
        if (!name(proc) || u32(proc + 0x200) != i || u32(proc + 0x600) != ni ||
            u32(proc + 0xa00) != no) return false;
        for (unsigned j = 0; j < ni; ++j)
            if (u32(proc + 0x204 + j * 4) != i * ni + j) return false;
        unsigned seen = 0;
        for (unsigned j = 0; j < no; ++j) {
            unsigned idx = u32(proc + 0x604 + j * 4) - i * no;
            if (idx >= no || (seen & (1u << idx))) return false;
            seen |= 1u << idx;
        }
    }
    return true;
}

// Only the measured contracts; never size a kernel allocation from
// an arbitrary client-supplied product of three counts.
inline uint32_t nativeTableBytes(const uint8_t *result) {
    const auto ni = u32(result + 0x48), no = u32(result + 0x90), np = u32(result + 0x94);
    if (ni == 1 && no == 7 && np == 1) return NativeExtraBytes;
    if (ni == CJProcedures && no == CJProcedures && np == CJProcedures) return CJExtraBytes;
    if (ni == 2 * SequenceProcedures && no == SequenceProcedures && np == SequenceProcedures)
        return SequenceExtraBytes;
    return 0;
}

struct NativeSource {
    uint64_t program, bytes;
    uint32_t ownerPid;

    bool contains(uint64_t offset, size_t len) const {
        return offset <= bytes && len <= bytes - offset;
    }
};

struct NativeEnvelope {
    uint64_t output, extra, handle;
    uint32_t tableBytes;
    uint8_t *metadata; // owned by the packet; only installed on a live, second-stage ticket

    enum class Error { None, Shape, Range, Read, Owner, Table };

    // read() is copyin on the original submitting thread. No pointer is
    // followed from a reply or from an earlier private worker request.
    template<class Read>
    Error decode(const X1ECdspAneReq &r, uint32_t scalarCapacity, NativeSource &src, Read read) {
        if (r.ucType != NativeControl || (r.selector != 2 && r.selector != 3) || r.isAsync ||
            r.scalarInCnt || scalarCapacity || r.structInSz != 32 || r.structOutCap ||
            u64(r.structIn + 8) != NativeArgumentBytes || u64(r.structIn + 24) != NativeOutputBytes)
            return Error::Shape;
        const uint64_t arg = u64(r.structIn), out = u64(r.structIn + 16);
        if (!nativeSpan(arg, NativeArgumentBytes) || !nativeSpan(out, NativeOutputBytes) ||
            !nativeDisjoint(arg, NativeArgumentBytes, out, NativeOutputBytes)) return Error::Range;
        uint64_t content[2];
        uint32_t owner;
        if (!read(arg, content, sizeof(content)) || !read(arg + 0x180, &owner, sizeof(owner)))
            return Error::Read;
        if (!owner || owner > INT32_MAX) return Error::Owner;
        if (!nativeSpan(content[0], content[1]) || content[1] > NativeMaxProgram ||
            !nativeDisjoint(content[0], content[1], out, NativeOutputBytes)) return Error::Range;
        if (r.selector == 3) {
            uint8_t first[NativeOutputBytes];
            if (!read(out, first, sizeof(first))) return Error::Read;
            const uint64_t table = u64(first + 0xd8);
            const uint32_t n = nativeTableBytes(first);
            if (!u64(first) || !n || u64(first + 0xe0) != n || !nativeSpan(table, n) ||
                !nativeDisjoint(table, n, out, NativeOutputBytes) ||
                !nativeDisjoint(table, n, arg, NativeArgumentBytes) ||
                !nativeDisjoint(table, n, content[0], content[1])) return Error::Table;
            tableBytes = n;
            extra = table;
            handle = u64(first);
        }
        output = out;
        src = {content[0], content[1], owner};
        return Error::None;
    }

    void pack(X1ECdspAneReq &r, const NativeCreate &create) const {
        __builtin_memset(r.structIn, 0, sizeof(r.structIn));
        __builtin_memcpy(r.structIn, &create, sizeof(create));
        r.structInSz = sizeof(create);
        r.structOutCap = NativeOutputBytes;
    }

    bool wantsMetadata() const { return extra && !metadata; }

    bool accepts(const X1ECdspAneResp &r) const {
        if (!output || r.kr) return true;
        if (r.structOutSz != NativeOutputBytes || !nativeTableBytes(r.structOut) ||
            (extra && nativeTableBytes(r.structOut) != tableBytes) ||
            u32(r.structOut + 0xb0) || u64(r.structOut + 0xb8)) return false;
        const uint64_t returned = u64(r.structOut);
        return returned && (!extra || (returned == handle && metadata));
    }

    template<class Write>
    bool store(const X1ECdspAneResp &r, Write write) const {
        if (!output || r.kr || !accepts(r)) return false;
        uint8_t header[NativeOutputBytes];
        __builtin_memcpy(header, r.structOut, sizeof(header));
        // User space owns both allocations. Never accept a worker-supplied
        // pointer/size; the framework itself derives all the array pointers.
        const uint64_t bytes = extra ? tableBytes : 0;
        __builtin_memcpy(header + 0xd8, &extra, sizeof(extra));
        __builtin_memcpy(header + 0xe0, &bytes, sizeof(bytes));
        if (extra && !write(extra, metadata, tableBytes)) return false;
        return write(output, header, sizeof(header));
    }
};
} // namespace opd_ane
