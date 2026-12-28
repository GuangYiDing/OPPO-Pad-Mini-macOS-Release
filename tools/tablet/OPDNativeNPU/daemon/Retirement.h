// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <dispatch/dispatch.h>

namespace npud {
// A peer can retain send rights after Free. Only a different User PD with
// a fresh arena may reclaim the capacity, never a second allocation here.
struct Retirement {
    uint32_t bytes = 0;
    uint64_t lastFree = 0;
    bool pressure = false;

    void retire(uint32_t size, uint64_t now) {
        bytes += size;
        lastFree = now;
    }
    bool due(uint32_t live, uint64_t now) const {
        return !live && bytes && (pressure || now - lastFree >= 30000000000ULL);
    }
};
// Only the serial owner reads/writes pending. Reopening is not allowed
// until the release block (including unmap and IOServiceClose) has returned.
struct PdClose {
    dispatch_group_t group = dispatch_group_create();
    bool pending = false;
    void begin(dispatch_queue_t owner, dispatch_block_t release, dispatch_block_t ready) {
        pending = true;
        dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            release();
            dispatch_async(owner, ^{
                pending = false;
                ready();
            });
        });
    }
};
} // namespace npud
