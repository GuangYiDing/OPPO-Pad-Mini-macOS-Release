// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../client/opd_npu_client.h"
#include "../dsp/graph_job.h"
#include "../dsp/opd_npu_ops.h"
#include <cstring>
#include <vector>

namespace npud {
// Only the daemon's copied and remapped spans determine scratch provenance.
// D3 outputs come last and must remain OUT even if an input is dropped.
// No mask, trailer or reserved word from the caller is an authority here.
inline bool sealJob(std::vector<uint8_t> &plan, const opd_npu_span *spans, unsigned nin,
                    unsigned nout, unsigned visible) {
    if (!nin || nin > 15 || !visible || visible > nout || nout > 16 - nin) return false;
    const unsigned end = nin + nout;
    OpdNpuJobTail tail{};
    for (unsigned i = 1; i < end; ++i) {
        const auto use = spans[i - 1].use;
        if (i < nin) {
            if (use != OPD_NPU_SPAN_IN && use != OPD_NPU_SPAN_CONST) return false;
        } else if (i < end - visible) {
            if (use != OPD_NPU_SPAN_SCRATCH) return false;
            tail.scratchMask |= 1u << i;
        } else if (use != OPD_NPU_SPAN_OUT) return false;
    }
    const auto bytes = plan.size();
    plan.resize(bytes + sizeof(tail));
    std::memcpy(plan.data() + bytes, &tail, sizeof(tail));
    return true;
}
} // namespace npud
