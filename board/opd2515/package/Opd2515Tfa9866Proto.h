// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Zero-kernel-dependency TFA9866 dual-speaker I2S/TDM slot configuration shared by:
//   - board/opd2515/package/Opd2515Rproc.cpp (runTfaInit, runTfaSlots)
//   - tests/tfa9866_host_test.cpp (Gate C Mac host ASan+UBSan real-source test)
#pragma once

#include <stdint.h>

#include "Opd2515Tfa9866Cnt.h"

namespace opd2515_tfa9866 {

constexpr uint8_t  kLeftAddr      = 0x34u;
constexpr uint8_t  kRightAddr     = 0x35u;
constexpr uint16_t kChipRev9866   = 0x9866u;

constexpr uint8_t  kRegControl0   = 0x00u;
constexpr uint8_t  kRegRev        = 0x03u;
constexpr uint8_t  kRegStatus0    = 0x10u;
constexpr uint8_t  kRegTdm0       = 0x20u;
constexpr uint8_t  kRegTdm1       = 0x21u;
constexpr uint8_t  kRegTdm2       = 0x22u;
constexpr uint8_t  kRegIntClear   = 0x44u;

// Field positions from OPPO's GPL driver for this tablet (codecs/tfa98xx-v6/tfa986x_tfafieldnames.h):
//   0x20 [15:12] bit clocks per frame, [11:10] sample size, [9:8] slot length, [7:6] slots per frame, [0] enable
//   0x21 [11:8]  TDMSPKS, the slot the speaker plays; [4] TDMSRC0E, sending on the bus (off here)
//   0x22 [3:0]   TDMSRC0S, the slot the chip sends its measurements on; no effect while sending is off
// Our bus has 32 clocks per frame, so the slots must have 16 bits: with 32-bit slots (0x0f21) slot 1 lies outside the frame.
constexpr uint16_t kTdm0Val32fs2s = 0x0021u;
constexpr uint16_t kTdm1Base      = 0x0007u;
constexpr unsigned kTdm1PlayShift = 8u;
constexpr uint16_t kTdm1PlayMask  = 0x0f00u;
constexpr uint16_t kTdm2Base      = 0x0210u;
constexpr uint16_t kTdm2SlotMask  = 0x000fu;

struct Tfa9866TdmConfig {
    uint8_t  i2cAddr;
    uint8_t  rxSlot;   // 0 = I2S Slot 0 (Left), 1 = I2S Slot 1 (Right)
    uint16_t reg20;
    uint16_t reg21;
    uint16_t reg22;
};

// Whether the two amplifiers exchange slots at the macOS display rotation `displayRot` (0..3, steps of 90 degrees).
// The rule is the closed loop's (#158), whose macOS orientation counts like the display rotation. The speaker of 0x34
// is on the short edge opposite the USB-C port: on the left of the picture at 270 degrees, on the right at 90.
static inline bool slotsSwappedForDisplayRotation(uint32_t displayRot) {
    return opd2515_tfa9866_cnt::shouldSwapSpeakerChannelsForMacOrient(static_cast<int32_t>(displayRot & 3u));
}

// Open loop: what the rproc worker knows about the slots of the amplifiers (runTfaInit, runTfaSlots).
constexpr uint64_t kSlotsRetryMs    = 1000u;  // first wait after a failed attempt; doubles up to kSlotsRetryMaxMs
constexpr uint64_t kSlotsRetryMaxMs = 64000u;

struct SlotsState {
    bool     ready = false;              // configured for the open loop and awake: slots may be written
    bool     amp[2] = {false, false};    // 0x34, 0x35 were configured by the last init
    int      applied = -1;               // swap state they hold: 1 swapped, 0 not, -1 unknown
    uint64_t retryAtMs = 0;              // no attempt before this time
    uint64_t retryDelayMs = kSlotsRetryMs;
};

// Whether to write slots now. Never while the amplifiers hold the closed loop's registers (`ampsFromCnt`: the DSP
// turns the channels there) or while the system sleeps.
static inline bool slotsNeedWrite(const SlotsState &s, bool ampsFromCnt, bool sleeping, uint32_t displayRot,
                                  uint64_t nowMs) {
    if (!s.ready || ampsFromCnt || sleeping || nowMs < s.retryAtMs) return false;
    return s.applied != (slotsSwappedForDisplayRotation(displayRot) ? 1 : 0);
}

// Records an attempt. `held` is the swap state the amplifiers hold after a failed one (-1 unknown); the next attempt
// waits, longer after each failure in a row.
static inline void slotsAttempted(SlotsState &s, uint32_t displayRot, bool ok, int held, uint64_t nowMs) {
    if (ok) {
        s.applied = slotsSwappedForDisplayRotation(displayRot) ? 1 : 0;
        s.retryAtMs = 0;
        s.retryDelayMs = kSlotsRetryMs;
        return;
    }
    s.applied = held;
    s.retryAtMs = nowMs + s.retryDelayMs;
    s.retryDelayMs = s.retryDelayMs * 2u > kSlotsRetryMaxMs ? kSlotsRetryMaxMs : s.retryDelayMs * 2u;
}

// The amplifiers sleep or hold the closed loop's registers: no bus access until they are configured or awake again.
static inline void slotsAsleep(SlotsState &s) {
    s.ready = false;
}

// Playback starts again after a sleep without a new init: write the slots once, whatever they held.
static inline void slotsAwake(SlotsState &s) {
    s.ready = s.amp[0] || s.amp[1];
    s.applied = -1;
    s.retryAtMs = 0;
    s.retryDelayMs = kSlotsRetryMs;
}

// Resolve per-amplifier I2S/TDM registers for OPD2515's dual TFA9866 speakers.
// Same slots as the stock ColorOS tfa98xx.cnt: 0x34 "speaker" plays slot 0, 0x35 "speakerR" plays slot 1 (Issue #105);
// `swapped` exchanges them. Fails closed for unknown addresses.
static inline bool tdmConfigForAddr(uint8_t i2cAddr, bool swapped, Tfa9866TdmConfig *out) {
    if (!out) {
        return false;
    }
    uint8_t slot = 0u;
    if (i2cAddr == kLeftAddr) {
        slot = 0u;
    } else if (i2cAddr == kRightAddr) {
        slot = 1u;
    } else {
        return false;
    }
    if (swapped) {
        slot ^= 1u;
    }
    out->i2cAddr = i2cAddr;
    out->rxSlot  = slot;
    out->reg20   = kTdm0Val32fs2s;
    out->reg21   = static_cast<uint16_t>(kTdm1Base | (slot << kTdm1PlayShift));
    out->reg22   = static_cast<uint16_t>(kTdm2Base | (slot & kTdm2SlotMask));
    return true;
}

} // namespace opd2515_tfa9866
