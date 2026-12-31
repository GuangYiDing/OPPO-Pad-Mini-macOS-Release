// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Gate C real-source host test for board/opd2515/package/Opd2515Tfa9866Proto.h.
// Regression coverage for Issue #105: dual TFA9866 speakers MUST map to distinct
// play slots. Expected values come from two sources outside this repository:
//   - field positions: tfa986x_tfafieldnames.h in OPPO's GPL source of this tablet (codecs/tfa98xx-v6)
//   - slots: the stock ColorOS tfa98xx.cnt, also quoted in the issue (0x34: 0x21[11:8] = 0, 0x35: 0x21[11:8] = 1)
// The rotation cases also use Opd2515Tfa9866Cnt.h: the open loop takes its channel swap rule from the closed loop.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "../board/opd2515/package/Opd2515Tfa9866Cnt.h"
#include "../board/opd2515/package/Opd2515Tfa9866Proto.h"

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

// OPPO's header writes a field as 0xRRPL: register RR, lowest bit P, length L + 1.
constexpr unsigned kTDMSLOTS  = 0x2061u; // slots per frame
constexpr unsigned kTDMSLLN   = 0x2081u; // slot length
constexpr unsigned kTDMSSIZE  = 0x20a1u; // sample size
constexpr unsigned kTDMNBCK   = 0x20c3u; // bit clocks per frame
constexpr unsigned kTDMSRC0E  = 0x2140u; // sending on the bus
constexpr unsigned kTDMSPKS   = 0x2183u; // slot the speaker plays
constexpr unsigned kTDMSRC0S  = 0x2203u; // slot the chip sends on

static unsigned field(const opd2515_tfa9866::Tfa9866TdmConfig &c, unsigned f) {
    const unsigned reg = f >> 8, v = reg == 0x20u ? c.reg20 : reg == 0x21u ? c.reg21 : c.reg22;
    return (v >> ((f >> 4) & 0xfu)) & ((2u << (f & 0xfu)) - 1u);
}

static void testDualTfa9866StereoSlotMapping() {
    using namespace opd2515_tfa9866;

    Tfa9866TdmConfig left{};
    Tfa9866TdmConfig right{};

    CHECK(tdmConfigForAddr(kLeftAddr, false, &left));
    CHECK(tdmConfigForAddr(kRightAddr, false, &right));
    CHECK(left.i2cAddr == 0x34u && left.rxSlot == 0u);
    CHECK(right.i2cAddr == 0x35u && right.rxSlot == 1u);

    // Fail-before-Fix invariant (240f12d): the two amplifiers must never play the same slot.
    CHECK(field(left, kTDMSPKS) != field(right, kTDMSPKS));
    CHECK(field(left, kTDMSPKS) == 0u);
    CHECK(field(right, kTDMSPKS) == 1u);
    CHECK(field(left, kTDMSRC0S) == 0u);
    CHECK(field(right, kTDMSRC0S) == 1u);

    // Both slots must fit into the frame. Stock: 64 clocks (code 2) and 32-bit slots (code 3). Our bus has 32 clocks
    // (48 kHz x 2 x 16 bit = 1.536 MHz, code 0), which leaves 16 bits for each of the two slots (code 0).
    for (const Tfa9866TdmConfig *c : {&left, &right}) {
        CHECK(field(*c, kTDMNBCK) == 0u);
        CHECK(field(*c, kTDMSLOTS) == 0u);
        CHECK(field(*c, kTDMSLLN) == 0u);
        CHECK(field(*c, kTDMSSIZE) == 0u);
        CHECK(field(*c, kTDMSRC0E) == 0u);
        CHECK((c->reg20 & 1u) == 1u);
    }

    // The whole values, as read back from both chips on the tablet.
    CHECK(left.reg20 == 0x0021u && left.reg21 == 0x0007u);
    CHECK(right.reg20 == 0x0021u && right.reg21 == 0x0107u);
}

// Open loop (default): in both landscape rotations the amplifier on the picture's left plays slot 0 (left). The
// speaker of 0x34 is opposite the USB-C port: on the left of the picture at 270 degrees, on the right at 90. Rotation
// 180 swaps as in the closed loop. Rotations are the macOS display rotation in steps of 90 degrees, as Opd2515TouchHid
// reports them; only the low two bits count.
static void testOpenLoopChannelsFollowDisplayRotation() {
    using namespace opd2515_tfa9866;
    struct Want {
        uint32_t rot;
        uint8_t  slot34, slot35;
        uint16_t reg21_34, reg21_35;
    };
    const Want wants[] = {
        {0u, 0u, 1u, 0x0007u, 0x0107u},
        {1u, 1u, 0u, 0x0107u, 0x0007u},
        {2u, 1u, 0u, 0x0107u, 0x0007u},
        {3u, 0u, 1u, 0x0007u, 0x0107u},
    };
    for (const Want &w : wants) {
        CHECK(slotsSwappedForDisplayRotation(w.rot) == slotsSwappedForDisplayRotation(w.rot + 4u));
        const bool swapped = slotsSwappedForDisplayRotation(w.rot);
        Tfa9866TdmConfig a34{}, a35{};
        CHECK(tdmConfigForAddr(kLeftAddr, swapped, &a34));
        CHECK(tdmConfigForAddr(kRightAddr, swapped, &a35));
        CHECK(a34.i2cAddr == 0x34u && a35.i2cAddr == 0x35u);
        CHECK(a34.rxSlot == w.slot34 && a35.rxSlot == w.slot35);
        CHECK(field(a34, kTDMSPKS) == w.slot34 && field(a35, kTDMSPKS) == w.slot35);
        CHECK(field(a34, kTDMSRC0S) == w.slot34 && field(a35, kTDMSRC0S) == w.slot35);
        CHECK(a34.reg21 == w.reg21_34 && a35.reg21 == w.reg21_35);
        CHECK(a34.reg20 == 0x0021u && a35.reg20 == 0x0021u); // the frame does not change with the rotation
        CHECK(field(a34, kTDMSRC0E) == 0u && field(a35, kTDMSRC0E) == 0u);
        CHECK((a34.reg21 & kTdm1PlayMask) >> kTdm1PlayShift == w.slot34); // the bits runTfaSlots() changes
        CHECK((a35.reg21 & kTdm1PlayMask) >> kTdm1PlayShift == w.slot35);
    }
}

// When the open loop writes slots (slotsNeedWrite) and what an attempt leaves behind (slotsAttempted, slotsAsleep,
// slotsAwake). runTfaSlots() asks on every pass of the rproc loop.
static void testOpenLoopSlotsState() {
    using namespace opd2515_tfa9866;

    // Only after an init that configured an amplifier, only on a change of swap state, and never while the
    // amplifiers hold the closed loop's registers or the system sleeps. Only the low two bits of the rotation count.
    SlotsState s{};
    CHECK(!slotsNeedWrite(s, false, false, 1u, 0u)); // nothing configured yet
    s.amp[0] = s.amp[1] = true;
    s.ready = true;
    s.applied = 0;
    for (uint32_t rot = 0; rot < 8u; ++rot) {
        const bool want = slotsSwappedForDisplayRotation(rot);
        CHECK(slotsNeedWrite(s, false, false, rot, 0u) == want);
        CHECK(!slotsNeedWrite(s, true, false, rot, 0u));
        CHECK(!slotsNeedWrite(s, false, true, rot, 0u));
    }
    s.applied = -1; // unknown: written at every rotation
    for (uint32_t rot = 0; rot < 4u; ++rot) CHECK(slotsNeedWrite(s, false, false, rot, 0u));

    // A success records the new state and stops the writes.
    slotsAttempted(s, 1u, true, -1, 10u);
    CHECK(s.applied == 1 && !slotsNeedWrite(s, false, false, 1u, 10u) && !slotsNeedWrite(s, false, false, 2u, 10u));
    CHECK(slotsNeedWrite(s, false, false, 3u, 10u));

    // A failure keeps the state the amplifiers went back to and retries later, waiting twice as long after each
    // failure in a row up to the cap; the next success resets the wait.
    slotsAttempted(s, 3u, false, 1, 100u);
    CHECK(s.applied == 1);
    CHECK(!slotsNeedWrite(s, false, false, 3u, 1099u) && slotsNeedWrite(s, false, false, 3u, 1100u));
    slotsAttempted(s, 3u, false, -1, 1100u);
    CHECK(s.applied == -1);
    CHECK(!slotsNeedWrite(s, false, false, 3u, 3099u) && slotsNeedWrite(s, false, false, 3u, 3100u));
    uint64_t now = 3100u;
    for (int i = 0; i < 10; ++i) {
        slotsAttempted(s, 3u, false, -1, now);
        now = s.retryAtMs;
    }
    CHECK(s.retryDelayMs == kSlotsRetryMaxMs);
    slotsAttempted(s, 3u, true, -1, now);
    CHECK(s.applied == 0 && s.retryAtMs == 0u && s.retryDelayMs == kSlotsRetryMs);

    // Sleep, closed loop or reset: no writes. Awake again without a new init: one write whatever they held.
    slotsAsleep(s);
    CHECK(!slotsNeedWrite(s, false, false, 1u, now) && !slotsNeedWrite(s, false, false, 0u, now));
    slotsAwake(s);
    CHECK(s.ready && s.applied == -1 && slotsNeedWrite(s, false, false, 0u, now));
    slotsAttempted(s, 0u, true, -1, now);
    CHECK(!slotsNeedWrite(s, false, false, 0u, now));

    // A retry still pending when playback stops for sleep does not delay the write after waking.
    slotsAttempted(s, 1u, false, 0, now);
    slotsAttempted(s, 1u, false, 0, s.retryAtMs);
    CHECK(s.retryAtMs > now && s.retryDelayMs > kSlotsRetryMs);
    slotsAsleep(s);
    slotsAwake(s);
    CHECK(s.retryAtMs == 0u && s.retryDelayMs == kSlotsRetryMs && slotsNeedWrite(s, false, false, 1u, now));

    // Awake without any configured amplifier: still nothing to write.
    SlotsState none{};
    slotsAwake(none);
    CHECK(!none.ready && !slotsNeedWrite(none, false, false, 1u, 0u));
}

// Closed loop (smartpa=1, #158): the amplifiers keep the container's registers and the DSP turns the channels. Its
// commands stay as they are, and the open loop swaps at exactly the same rotations, so both paths put the same channel
// on each speaker.
static void testClosedLoopRotationUnchangedAndAgrees() {
    const uint8_t normal[6] = {0x00u, 0x80u, 0x3eu, 0x00u, 0x01u, 0x00u};
    const uint8_t swap[6]   = {0x00u, 0x80u, 0x3eu, 0x00u, 0x10u, 0x00u};
    for (int32_t rot = 0; rot < 4; ++rot) {
        uint8_t cmd[6] = {};
        bool closedSwapped = false;
        CHECK(opd2515_tfa9866_cnt::encodeTfaRotationCmdForMacOrient(rot, cmd, &closedSwapped));
        const bool wantSwap = rot == 1 || rot == 2;
        CHECK(closedSwapped == wantSwap);
        CHECK(std::memcmp(cmd, wantSwap ? swap : normal, sizeof(cmd)) == 0);
        CHECK(opd2515_tfa9866::slotsSwappedForDisplayRotation(static_cast<uint32_t>(rot)) == closedSwapped);
    }
}

static void testFailClosedOnInvalidInputs() {
    using namespace opd2515_tfa9866;

    Tfa9866TdmConfig cfg{};
    CHECK(!tdmConfigForAddr(kLeftAddr, false, nullptr));
    CHECK(!tdmConfigForAddr(kLeftAddr, true, nullptr));
    CHECK(!tdmConfigForAddr(0x00u, false, &cfg));
    CHECK(!tdmConfigForAddr(0x36u, false, &cfg));
    // WAS4783 shares I2C20 bus; must never match TFA9866
    CHECK(!tdmConfigForAddr(0x42u, false, &cfg) && !tdmConfigForAddr(0x42u, true, &cfg));
}

int main() {
    testDualTfa9866StereoSlotMapping();
    testOpenLoopChannelsFollowDisplayRotation();
    testOpenLoopSlotsState();
    testClosedLoopRotationUnchangedAndAgrees();
    testFailClosedOnInvalidInputs();
    std::printf("PASS: tfa9866_host_test (5/5 suites: stereo L/R play slot 0x34->0 / 0x35->1, open-loop slots follow "
                "display rotation 0/90/180/270, open-loop slots state and retries, closed-loop rotation unchanged, "
                "fail-closed invalid addr)\n");
    return 0;
}
