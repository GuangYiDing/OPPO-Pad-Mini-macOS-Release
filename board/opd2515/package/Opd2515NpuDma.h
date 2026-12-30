// SPDX-License-Identifier: BSD-2-Clause-Patent
// One User PD per NPU client. The page tables, shell heap and controls are
// private; only arena is mapped into the host process.
#pragma once
#include "Opd2515NpuAbi.h"
#include <IOKit/IOBufferMemoryDescriptor.h>

constexpr uint32_t kOpdNpuControlBytes = 4u * 4096u; // FastRPC control slots, not allocation alignment
constexpr uint32_t kOpdNpuHeapBytes = 32u << 20;
struct OpdNpuDma {
    IOBufferMemoryDescriptor *arena;
    uint8_t *arenaVA;
    uint8_t *controlVA;
    uint64_t arenaDsp;
    uint64_t controlDsp;
    uint64_t heapDsp;
    void *state;
};

// The caller serializes mapping transitions and drains users before withdrawal.
// On a failed transition state != nullptr means the mapping is quarantined.
bool opd_npu_dma_open(OpdNpuDma &dma);
bool opd_npu_dma_completed(const OpdNpuDma &dma);
bool opd_npu_dma_live(const OpdNpuDma &dma);
bool opd_npu_dma_fenced();
// Once a PD may exist, only a confirmed RELEASE permits clearing the match.
bool opd_npu_dma_close(OpdNpuDma &dma, bool producerGone);
