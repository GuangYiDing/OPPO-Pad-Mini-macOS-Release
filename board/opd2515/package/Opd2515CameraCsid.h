// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): the status registers of the camera receiver (CSID 1080) and of the write engine behind it (client 23 of
// the TFE 1080). No kernel dependency: tests/camera_csid_host_test.cpp and tests/camera_ring_host_test.cpp build this file too.
//
// Offsets: OPPO's cam_ife_csid_common_reg_v1.h and cam_tfe1080.h. How they behave: cam_irq_controller.c.
#ifndef OPD2515_CAMERA_CSID_H
#define OPD2515_CAMERA_CSID_H

#include <stdint.h>

namespace opd2515_cam_csid {

constexpr uint32_t kCsidIrqCmd    = 0x110u;   // 1 = the clear registers of all groups count
constexpr uint32_t kCsidTopStatus = 0x180u, kCsidTopMask = 0x184u, kCsidTopClear = 0x188u;
constexpr uint32_t kCsidBufStatus = 0x1a0u, kCsidBufMask = 0x1a4u, kCsidBufClear = 0x1a8u;
constexpr uint32_t kCsidRxStatus  = 0x1b0u, kCsidRxMask  = 0x1b4u, kCsidRxClear  = 0x1b8u;
constexpr uint32_t kCsidRdiStatus = 0x224u, kCsidRdiMask = 0x228u, kCsidRdiClear = 0x22cu;
constexpr uint32_t kBufDoneRdi0   = 1u << 16;   // the write engine has finished a frame
constexpr uint32_t kTopBufDone    = 1u << 3;    // in the top group: a finished frame gives an interrupt

struct Events { uint32_t top, buf, rdi, rx; };

// Reads what has happened since the last time and clears that, not more.
//
// A clear register keeps what was written to it last, and one command makes the clear registers of all groups count at once.
// So every one of them gets exactly what was read, a zero included. If a register is left out because there was nothing to
// clear, it still has the bit from before, and the command then erases an event that came after the read: a frame is finished,
// and the driver learns of it only when the next one is.
template <class Io>
static inline Events acknowledge(Io &io) {
    Events e;
    e.top = io.rd(kCsidTopStatus);
    e.buf = io.rd(kCsidBufStatus);
    e.rdi = io.rd(kCsidRdiStatus);
    e.rx  = io.rd(kCsidRxStatus);
    if ((e.top | e.buf | e.rdi | e.rx) == 0u) return e;
    io.wr(kCsidTopClear, e.top);
    io.wr(kCsidBufClear, e.buf);
    io.wr(kCsidRdiClear, e.rdi);
    io.wr(kCsidRxClear, e.rx);
    io.wr(kCsidIrqCmd, 1u);
    return e;
}

// ---- Write engine ----
constexpr uint32_t kBus = 0x1000u, kClient = 23u, kWm = kBus + 0x500u + kClient * 0x100u;
constexpr uint32_t kWmFifo = 0x98u;   // addr_status_2 in cam_tfe1080.h, printed as "fifo cnt" by cam_vfe_bus_ver3.c

// What it says about itself, to be read when it has stopped. The names are those stock prints them with.
struct EngineState {
    uint32_t used, last, fifo, now;              // address used last, address of the last frame, addresses waiting, at work on
    uint32_t irq0, irq1, ccif, overflow, size;   // the last three have one bit for each client
};
template <class Io>
static inline EngineState readEngine(Io &io) {
    EngineState s;
    s.used = io.rd(kWm + 0x90u);
    s.last = io.rd(kWm + 0x94u);
    s.fifo = io.rd(kWm + kWmFifo);
    s.now  = io.rd(kWm + 0x9cu);
    s.irq0 = io.rd(kBus + 0x28u);
    s.irq1 = io.rd(kBus + 0x2cu);
    s.ccif = io.rd(kBus + 0x64u);
    s.overflow = io.rd(kBus + 0x68u);
    s.size     = io.rd(kBus + 0x70u);
    return s;
}

// The likely reason, for the log.
static inline const char *whyStopped(const EngineState &s) {
    constexpr uint32_t mine = 1u << kClient;
    if ((s.overflow & mine) != 0u) return "overflow";
    if ((s.ccif & mine) != 0u) return "input out of step";
    if ((s.size & mine) != 0u) return "wrong size";
    return s.fifo == 0u ? "no address left" : "it still has addresses";
}

} // namespace opd2515_cam_csid

#endif // OPD2515_CAMERA_CSID_H
