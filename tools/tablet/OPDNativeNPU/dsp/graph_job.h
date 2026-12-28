// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private daemon RPC. Argument 0 is the exact method-10 plan followed by
// this input trailer. No extra argument: the 15 external slots and the
// final, distinct OpdNpuStats output retain their original indices.
#pragma once
#include <stdint.h>
#define OPD_NPU_METHOD_GRAPH_JOB 15u

typedef struct {
    // Bit i denotes writable FastRPC argument i, not client span i.
    // This is valid on the cold call too, unlike the kernel cache hint.
    uint32_t scratchMask;
} OpdNpuJobTail;
