// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the actual diagnostic plans through the portable FastRPC entry.
#include "diagnostics.h"
extern "C" {
#include "opd_internal.h"
}
#include <cassert>
int main() {
    unsigned cases = 0;
    auto invoke = [&](const opd_npu_input *in, unsigned nin, opd_npu_output out, const opd_diag::Case &test,
                      bool hmx, opd_diag::Timing &timing) {
        unsigned nops = unsigned(test.ops.size());
        assert(nin + 1 <= MAX_ARGS && !hmx);
        Arg args[MAX_ARGS]{};
        for (unsigned i = 0; i < nin; ++i)
            args[i].buf = {const_cast<void *>(in[i].data), uint32_t(in[i].bytes)};
        args[nin].buf = {out.data, uint32_t(out.bytes)};
        uint32_t cmd = 1, data[2 + opd_diag::maxCaseOps]{};
        Arg ctrl[2]{};
        ctrl[0].buf = {&cmd, 4};
        ctrl[1].buf = {data, sizeof(data)};
        assert(!opd_npu_skel_handle_invoke(0, X1E_NPU_SCALARS_MAKE(11, 1, 0), ctrl));
        int rc = opd_npu_skel_handle_invoke(0, X1E_NPU_SCALARS_MAKE(10, nin, 1), args);
        if (rc) return rc;
        cmd = 2;
        assert(!opd_npu_skel_handle_invoke(0, X1E_NPU_SCALARS_MAKE(11, 1, 1), ctrl));
        assert(data[0] == nops);
        for (unsigned i = 0; i < nops; ++i) timing.us += data[2 + i];
        assert(timing.us == data[1]);
        cmd = OPD_NPU_PROFILE_DETAIL;
        ctrl[1].buf = {&timing.profile, sizeof(timing.profile)};
        assert(!opd_npu_skel_handle_invoke(0, X1E_NPU_SCALARS_MAKE(11, 1, 1), ctrl));
        assert(timing.profile.count == nops && timing.profile.total == data[1]);
        for (unsigned i = 0; i < nops; ++i) {
            assert(timing.profile.op[i].backend == OPD_NPU_BACKEND_SCALAR);
            assert(timing.profile.op[i].us == data[2 + i]);
        }
        ctrl[1].buf.bytes = 8 + nops * sizeof(OpdNpuOpProfile) - 1;
        assert(opd_npu_skel_handle_invoke(0, X1E_NPU_SCALARS_MAKE(11, 1, 1), ctrl) == SHORT_BUFFER);
        ++cases;
        return 0;
    };
    int rc = opd_diag::cases(invoke, false);
    if (!rc) std::printf("DSP: %u diagnostic graphs and per-op timing passed on host\n", cases);
    return rc;
}
