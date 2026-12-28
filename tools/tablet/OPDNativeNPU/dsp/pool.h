// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "opd_internal.h"
enum { MAX_WORKERS = 6 };
typedef void (*BandFn)(unsigned tid, unsigned workers, void *ctx);
#ifdef __hexagon__
void poolStart(unsigned units);
void poolStop(void);
unsigned parallel(unsigned jobs, BandFn fn, void *ctx);
#else
static inline unsigned parallel(unsigned jobs, BandFn fn, void *ctx) {
    if (jobs) fn(0, 1, ctx);
    return !!jobs;
}
#endif
