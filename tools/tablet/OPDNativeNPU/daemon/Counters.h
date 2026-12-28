// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// INFO on the bootstrap port, not on a session: read-only accounting for
// opd-npu stress. No client identity, graph or timing data.
namespace npud {
struct Counters {
    uint32_t sessions, regions, graphs, bytes, started, finished, errors;
};
} // namespace npud
