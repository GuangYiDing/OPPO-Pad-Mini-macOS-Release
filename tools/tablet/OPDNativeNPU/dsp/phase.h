// SPDX-License-Identifier: BSD-2-Clause-Patent
// Method 11 diagnostic extension. Measured on the dispatching thread:
// join_us is contained in the stage that issued the work, not additive.
#pragma once
#include <stdint.h>
enum { OPD_PROFILE_PHASES = 4 };
typedef struct {
    uint32_t pack_us, hmx_us, unpack_us, join_us;
} OpdPhase;

#ifdef __hexagon__
#include "opd_internal.h"
extern OpdPhase *opPhase;
static inline uint32_t phaseStart(void) {
    return opPhase ? (uint32_t)HAP_perf_get_time_us() : 0;
}
#define PHASE_END(start, field)                                                                            \
    do {                                                                                                   \
        if (opPhase) opPhase->field += phaseStart() - (start);                                             \
    } while (0)
#endif
