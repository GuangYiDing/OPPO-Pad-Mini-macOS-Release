// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS 27.3 request and callback layouts adapted from sqlsec/Snapdragon-Hackintosh
// eaa3489, tools/cdsp-npu/ane_system/x1e_aned.mm. See ../LICENSE.sqlsec.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#pragma once
#include "Opd2515AneAbi.h"
#include "Opd2515AneCompiled.h"
#include <cstring>
#include <cerrno>

namespace opd_ane {

enum class SymbolMap { Local, Sequence, CJ };

// All values are copied from the kernel request snapshot, not application memory.
struct Request {
    uint64_t program, transaction;
    uint32_t proc, nin, nout;
    uint32_t inputs[255], outputs[255];

    template <class T> static T read(const X1ECdspAneReq &r, size_t offset) {
        T result;
        memcpy(&result, r.structIn + offset, sizeof(result));
        return result;
    }
    static bool order(const X1ECdspAneReq &r, uint32_t *ids, uint32_t start, uint32_t count, uint32_t first) {
        // Native sequence programs concatenate the symbol maps of all widths.
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t index = read<uint32_t>(r, 0x420 + 4 * (start + i)) - first;
            uint32_t sid = read<uint32_t>(r, 0x024 + 4 * (start + i));
            if (index >= count || ids[index] || !sid) return false;
            ids[index] = sid;
        }
        return true;
    }
    const char *decode(const X1ECdspAneReq &r, SymbolMap map = SymbolMap::Local) {
        if (r.structInSz < 0x820 || r.structInSz > X1E_ANE_MAX_STRUCT) return "bad-size";
        program = read<uint64_t>(r, 0);
        transaction = read<uint64_t>(r, 8);
        proc = read<uint32_t>(r, 0x01c);
        nin = read<uint32_t>(r, 0x020);
        nout = read<uint32_t>(r, 0x81c);
        if (!nin || nin >= 255 || !nout || nout > 255 - nin) return "bad-count";
        const bool global = map != SymbolMap::Local;
        if (global) {
            const bool cj = map == SymbolMap::CJ;
            if (proc >= (cj ? CJProcedures : SequenceProcedures) || nin != (cj ? 1u : 2u) ||
                nout != 1 || r.structInSz != 3152) return "native-interface";
            for (unsigned i = 0; i < nin + nout; ++i)
                if (read<uint32_t>(r, 0x82c + 4 * i)) return "native-offset";
        }
        if (!order(r, inputs, 0, nin, global ? nin * proc : 0)) return "input-symbols";
        if (!order(r, outputs, nin, nout, global ? proc : 0)) return "output-symbols";
        for (uint32_t i = 0; i < nout; ++i) {
            for (uint32_t j = 0; j < nin; ++j)
                if (outputs[i] == inputs[j]) return "surface-alias";
            for (uint32_t j = 0; j < i; ++j)
                if (outputs[i] == outputs[j]) return "surface-alias";
        }
        return nullptr;
    }
    void reply(const X1ECdspAneReq &r, X1ECdspAneResp &out, bool ok, int32_t error) const {
        const uint64_t cb[8] = {program, transaction, 0, 0, ok ? 0u : uint32_t(error), ok ? 4u : 0u};
        out.structOutSz = r.structOutCap < sizeof(cb) ? r.structOutCap : sizeof(cb);
        memcpy(out.structOut, cb, out.structOutSz);
        if (!r.isAsync || (r.scalarInCnt && r.scalarIn[0] == 1)) return;
        out.sendAsync = 1;
        out.asyncStatus = ok ? 0 : error;
        out.asyncRefCnt = 13;
        out.asyncRefs[0] = ok ? 0 : 1;
        out.asyncRefs[1] = uint32_t(transaction);
        out.asyncRefs[2] = transaction >> 32;
        out.asyncRefs[3] = program >> 32;
        out.asyncRefs[4] = uint32_t(program);
        out.asyncRefs[7] = ok ? 4 : 0;
    }
};

// 26C5035r E5RT allocates one extra cache line for each sequence input.
// The extra 64 bytes are not a row or an additional tensor element.
inline bool sequenceViews(uint32_t width, uint32_t classes, size_t image, size_t position, size_t output) {
    const size_t row = (size_t(classes) * 2 + 63) & ~size_t(63);
    return width && classes && image == size_t(width) * 4 * 32 * 2 + 64 &&
           position == 5000 * 128 * 2 + 64 && output == size_t(width) * row;
}

// Espresso uses 64-byte row pitch and page-rounded views; use the
// procedure's width, never infer a shape from the rounded allocation.
inline bool cjViews(uint32_t width, size_t image, size_t output) {
    auto fits = [](size_t actual, size_t n) {
        return actual == n || actual == ((n + 4095) & ~size_t(4095)) ||
               actual == ((n + 16383) & ~size_t(16383));
    };
    return width && width <= 3000 && fits(image, 128 * ((2 * width + 63) & ~63u)) &&
           fits(output, 4 * ((width + 3) / 4) * 384);
}

// Public procedure aliases can share one compiled graph. A failed graph
// must not run again, even through another alias or a direct detector call.
struct GraphStatus {
    int terminal = 0;
    void record(int rc) {
        if (rc == EIO || rc == ENOTSUP) terminal = rc;
    }
};

// Decisions apply only to one prepared model/procedure in this service lifetime.
// A transport refusal is not a numerics verdict. The caller serves the independent
// CPU output while checking, including on the third matching invocation.
struct Gate {
    static constexpr unsigned required = 3;
    unsigned matches = 0;
    bool demoted = false;
    bool promoted() const { return !demoted && matches >= required; }
    void compare(bool matched) {
        if (!matched) demoted = true;
        else if (!demoted && matches < required) ++matches;
    }
};

} // namespace opd_ane
