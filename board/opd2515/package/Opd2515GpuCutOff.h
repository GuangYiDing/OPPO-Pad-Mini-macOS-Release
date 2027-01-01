/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * How a GPU that is stuck is switched off. The part that needs no kernel, shared by the driver (Opd2515GpuProbe.cpp) and the host test
 * (tests/gpu_cut_off_host_test.cpp).
 *
 * A GPU that has finished its work is laid down by its own controller (GMU). One that stands in a shader may still have reads and writes
 * under way, and the controller waits for it in vain. OPPO's published driver has an order of its own for that, adreno_gen8_gmu.c:
 * gen8_gmu_irq_disable(), then gen8_gmu_pwrctrl_suspend(). This is the same order. What differs from an ordinary power-down: what is
 * inside the GPU is thrown away first (GBIF reinit), and the way to the memory stays shut until the power is off. An ordinary power-down
 * takes its halts back at the end, because nothing comes any more; a shader that still runs would go on at once.
 */
#ifndef OPD2515_GPU_CUT_OFF_H
#define OPD2515_GPU_CUT_OFF_H

#include <stdint.h>

#include "Opd2515Gen8Regs.h"

namespace opd2515_gpu_cut_off {

using namespace opd2515_gen8;

constexpr uint32_t kReinitGxIdle = 1u << 0;     // GEN8_GBIF_REINIT_GX_IDLE_MASK
constexpr uint32_t kArbHalt      = 1u << 1;     // GEN8_GBIF_ARB_HALT_MASK
constexpr uint32_t kWaitUs       = 100000u;     // both, as the stock driver waits
constexpr uint32_t kVoteUs       = 1000u;       // for each of the controller's votes
constexpr uint32_t kVotes        = 10u;         // GEN8_RSCC_TCS0..9_DRV0_STATUS, bit 0: done
constexpr uint32_t kVote0 = 0x0034au, kVoteStep = 0xa8u;

struct Seen {
    bool votesDone, emptied, halted;
};

// Io: write(register, value), flush(), wait / waitRscc(register, mask, wanted, microseconds), which say whether it came, say(what was
// seen), gpuOff() for the GPU's own switch (GX) and controllerOff() for the sleep sequence of the controller's part (RSCC).
template <class Io>
Seen run(Io &io) {
    Seen s = { true, false, false };
    io.write(GMU_GMU2HOST_INTR_MASK, 0xffffffffu);
    io.write(GMU_AO_HOST_INTERRUPT_MASK, 0xffffffffu);
    io.write(GMU_GMU2HOST_INTR_CLR, 0xffffffffu);
    io.write(GMU_AO_HOST_INTERRUPT_CLR, 0xffffffffu);

    io.write(GPU_GMU_CX_GMU_CX_FALNEXT_INTF, 1u);   // the memory's bus does not fall asleep meanwhile
    for (uint32_t i = 0; i < kVotes; ++i)
        if (!io.waitRscc(kVote0 + i * kVoteStep, 1u, 1u, kVoteUs)) s.votesDone = false;
    io.write(GMU_AHB_FENCE_STATUS_CLR, 7u);
    io.write(GMU_AO_AHB_FENCE_CTRL, 0u);            // or the writes below are dropped while the GPU's switch is off
    io.flush();
    io.write(GMU_CM3_SYSRESET, 1u);

    io.write(GBIF_REINIT_ENABLE, 1u);
    io.write(GBIF_REINIT_DONE, 0u);                 // this write starts it
    s.emptied = io.wait(GBIF_REINIT_DONE, kReinitGxIdle, kReinitGxIdle, kWaitUs);

    io.write(GBIF_HALT, kArbHalt);                  // not taken back: the power-down does that
    s.halted = io.wait(GBIF_HALT_ACK, kArbHalt, kArbHalt, kWaitUs);

    io.say(s);                                      // before the switches: should one of them never return, this is known
    io.gpuOff();
    io.controllerOff();
    return s;
}

}  // namespace opd2515_gpu_cut_off

#endif
