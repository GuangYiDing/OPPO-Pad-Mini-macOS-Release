// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../opd_npu.h"

namespace npud {
// Separate histories by source. All repeatable graph errors (DSP -1..-9
// and transport busy) fit even if a client alternates them. Never allocate
// unbounded storage for arbitrary device status values.
struct ErrorLimit {
    struct Entry {
        opd_npu_status status;
        unsigned count;
    };
    Entry entries[16]{};
    unsigned next = 0;

    bool allow(opd_npu_status status) {
        for (auto &e : entries) {
            if (!e.count || e.status.domain != status.domain || e.status.detail != status.detail) continue;
            if (e.count == 10) return false;
            ++e.count;
            return true;
        }
        entries[next++ % 16] = {status, 1};
        return true;
    }
};

struct LogLimits {
    bool modes[2]{};
    ErrorLimit call, startup, open, release;

    void beginSession() { modes[0] = modes[1] = false; }
    bool firstMode(bool direct) {
        if (modes[direct]) return false;
        modes[direct] = true;
        return true;
    }
};
} // namespace npud
