// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Private bootstrap INFO is intentionally separate from per-session INFO.
// Include once in diagnostic executables that embed the standalone client.
#include "opd_npu_client.cpp"
#include "../daemon/Counters.h"

namespace npud {
inline bool counters(Counters &out) {
    mach_port_t service = 0;
    if (bootstrap_look_up(bootstrap_port, serviceName(), &service)) return false;
    Request q{};
    Response r{};
    int e = exchange(service, Info, q, sizeof(q), r, now() + NSEC_PER_SEC);
    mach_port_deallocate(mach_task_self(), service);
    if (!e) memcpy(&out, &r.info, sizeof(out));
    return !e;
}
} // namespace npud
