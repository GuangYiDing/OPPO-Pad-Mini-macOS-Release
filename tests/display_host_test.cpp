// Gate C real shared-source host unit test for BOE XN254 OLED / DPU 13.0 / DSI0 protocol codec.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../board/opd2515/package/Opd2515DisplayProto.h"

#include "../board/opd2515/package/Opd2515Backlight.h"
using namespace opd2515_disp;

static void test_fps_modes_and_batches() {
    assert(findModeByHz(144u) && findModeByHz(144u)->timingId == kTimingId144Hz && findModeByHz(144u)->dcs2fVal == 0x00u);
    assert(findModeByHz(120u) && findModeByHz(120u)->timingId == kTimingId120Hz && findModeByHz(120u)->dcs2fVal == 0x01u);
    assert(findModeByHz(90u)  && findModeByHz(90u)->timingId  == kTimingId90Hz  && findModeByHz(90u)->dcs2fVal  == 0x02u);
    assert(findModeByHz(60u)  && findModeByHz(60u)->timingId  == kTimingId60Hz  && findModeByHz(60u)->dcs2fVal  == 0x03u);
    assert(findModeByHz(75u) == nullptr);
    assert(findModeByTimingId(1000u)->hz == 120u);
    assert(findModeByTimingId(1001u)->hz == 144u);
    assert(findModeByTimingId(1002u)->hz == 90u);
    assert(findModeByTimingId(1003u)->hz == 60u);
    assert(findModeByTimingId(999u) == nullptr);

    // 144 Hz batch exact live.dts verification
    DsiCmdBatch b144 = {};
    assert(buildFpsSwitchBatch(144u, &b144));
    assert(b144.count == 9u);
    assert(b144.cmds[0].words[0] == 0x8015002fu); // DCS 2F 00
    assert(b144.cmds[1].words[0] == 0xc0390006u); // Page 0 unlock (6 bytes)
    assert(b144.cmds[1].words[1] == 0x52aa55f0u);
    assert(b144.cmds[1].words[2] == 0x00000008u);
    assert(b144.cmds[2].words[0] == 0x8015416fu); // 6F 41
    assert(b144.cmds[3].words[0] == 0x80154bbeu); // BE 4B
    assert(b144.cmds[4].words[2] == 0x00000808u); // Page 8 unlock (08 08)
    assert(b144.cmds[5].words[0] == 0x8015106fu); // 6F 10
    assert(b144.cmds[6].words[0] == 0xc0390011u); // B7 17 bytes
    assert(b144.cmds[6].nWords == 6u);
    assert((b144.cmds[6].words[4] >> 8) == 0x08ca08u); // bytes 13..15 = 08 ca 08
    assert((b144.cmds[6].words[5] & 0xffu) == 0xcau);  // byte 16 = ca
    assert(b144.cmds[7].words[0] == 0x8015206fu); // 6F 20
    assert(b144.cmds[8].words[0] == 0xc039000fu); // B7 15 bytes
    assert(b144.cmds[8].words[1] == 0x093809b7u); // b7 09 38 09

    // 120 / 90 / 60 Hz specific values
    DsiCmdBatch b120 = {}, b90 = {}, b60 = {};
    assert(buildFpsSwitchBatch(120u, &b120));
    assert(b120.cmds[0].words[0] == 0x8015012fu);
    assert(b120.cmds[3].words[0] == 0x80154bbeu);
    assert(b120.cmds[8].words[1] == 0x06fe06b7u); // b7 06 fe 06

    assert(buildFpsSwitchBatch(90u, &b90));
    assert(b90.cmds[0].words[0] == 0x8015022fu);
    assert(b90.cmds[3].words[0] == 0x801540beu); // BE 40

    assert(buildFpsSwitchBatch(60u, &b60));
    assert(b60.cmds[0].words[0] == 0x8015032fu);
    assert(b60.cmds[3].words[0] == 0x80155fbeu); // BE 5F

    DsiCmdBatch bad = {};
    assert(!buildFpsSwitchBatch(48u, &bad));
}

static void testScreenOffPacing() {
    assert(screenOffDelayUs(false, 100, 101) == 0);
    assert(screenOffDelayUs(true, 0, 101) == 0);
    assert(screenOffDelayUs(true, 101, 100) == 0);
    assert(screenOffDelayUs(true, 100, 50100) == 450000);
    assert(screenOffDelayUs(true, 100, 500099) == 1);
    assert(screenOffDelayUs(true, 100, 500100) == 0);
    assert(screenOffDelayUs(true, 100, UINT64_MAX) == 0);
    assert(screenOffTimerUs(0) == 0);
    assert(screenOffTimerUs(123) == 123);
    assert(screenOffTimerUs(500000) == 100000);
}

static void test_ulps_helpers() {
    // Active-low bits [12:8] in DSI_LANE_STATUS (+0x0a8)
    assert(dsiLanesInUlps(0x00001f00u) == 0x00u); // all 5 active (none in ULPS)
    assert(dsiLanesInUlps(0x00000000u) == 0x1fu); // all 5 in ULPS
    assert(dsiLanesInUlps(0x00001000u) == 0x0fu); // 4 data lanes in ULPS, clk active
    assert(dsiLanesInUlps(0x00000f00u) == 0x10u); // clk lane in ULPS only

    // DSI PHY v7.2 (+0x148 active-LOW ULPS status, +0x14c active-HIGH idle status)
    assert(dsiPhyLanesInUlps(0x1fu) == 0x00u);
    assert(dsiPhyLanesInUlps(0x00u) == 0x1fu);
    assert(dsiPhyLanesInUlps(0x10u) == 0x0fu);
    assert(dsiPhyLanesIdle(0x1fu, kDsiLanesAll5));
    assert(!dsiPhyLanesIdle(0x1eu, kDsiLanesAll5));

    // Preserve bit 24 on exit/clear/idle per msm_drm.ko dsi_ctrl_hw_cmn_ulps_exit
    const uint32_t cur = 0x0100001fu;
    assert(dsiUlpsReqWord(0x01000000u, kDsiLanesAll5) == 0x0100001fu);
    assert(dsiUlpsExitWord(cur, kDsiLanesAll5) == 0x01001f00u);
    assert(dsiUlpsClearWord(cur, kDsiLanesAll5) == 0x011f0000u);
    assert(dsiUlpsIdleWord(cur) == 0x01000000u);
}

static void test_dci_p3_edid_chromaticity() {
    // Verify sRGB round-trip matches standard EDID bytes
    uint8_t srgb[10] = {};
    encodeEdidChromaticityQ16(41943u, 21627u, 19661u, 39322u, 9830u, 3932u, 20493u, 21561u, srgb);
    // Red (0.64, 0.33) -> 655/1024 (0x28f -> hi=0xa3, lo=3), 338/1024 (0x152 -> hi=0x54, lo=2)
    assert(srgb[2] == 0xa3u);
    assert(srgb[3] == 0x54u);

    // Verify BOE XN254 DCI-P3 D65 (R: 0.680,0.320 G: 0.265,0.690 B: 0.150,0.060 W: 0.3127,0.3290)
    uint8_t p3[10] = {};
    encodeEdidChromaticityQ16(kP3RedX_Q16, kP3RedY_Q16, kP3GreenX_Q16, kP3GreenY_Q16,
                              kP3BlueX_Q16, kP3BlueY_Q16, kD65WhiteX_Q16, kD65WhiteY_Q16, p3);
    // Reconstruct 10-bit values and verify within 0.002 of DCI-P3 spec
    uint32_t rx = (uint32_t(p3[2]) << 2) | ((p3[0] >> 6) & 3u);
    uint32_t ry = (uint32_t(p3[3]) << 2) | ((p3[0] >> 4) & 3u);
    uint32_t gx = (uint32_t(p3[4]) << 2) | ((p3[0] >> 2) & 3u);
    uint32_t gy = (uint32_t(p3[5]) << 2) | (p3[0] & 3u);
    uint32_t bx = (uint32_t(p3[6]) << 2) | ((p3[1] >> 6) & 3u);
    uint32_t by = (uint32_t(p3[7]) << 2) | ((p3[1] >> 4) & 3u);
    uint32_t wx = (uint32_t(p3[8]) << 2) | ((p3[1] >> 2) & 3u);
    uint32_t wy = (uint32_t(p3[9]) << 2) | (p3[1] & 3u);
    assert(rx == 696u && ry == 328u);   // 0.6797, 0.3203
    assert(gx == 271u && gy == 707u);   // 0.2646, 0.6904
    assert(bx == 154u && by == 61u);    // 0.1504, 0.0596
    assert(wx == 320u && wy == 337u);   // 0.3125, 0.3291
}

static void testNativeBrightness() {
    using namespace opd2515_bl;
    assert(pctFromFixedNits(-1) == 5 && pctFromFixedNits(0) == 5);
    assert(pctFromFixedNits(300 << 16) == 50 && pctFromFixedNits(INT32_MAX) == 100);
    assert(pctFromSlider(0) == 5 && pctFromSlider(65536) == 100);
    assert(pctFromSlider(UINT32_MAX) == 100 && dbv(100) == kDsiBlNormalMax);
    for (int p = 5; p <= 100; ++p) {
        assert(pctFromSlider(slider(p)) == static_cast<unsigned>(p));
        assert(pctFromFixedNits((6 * p) << 16) == static_cast<unsigned>(p));
        assert(dbv(p) > 0 && dbv(p) <= kDsiBlNormalMax);
        if (p > 5) assert(dbv(p) > dbv(p-1));
    }
}

static void test_dpu_vblank_irq_state_machine() {
    // Independent hardware truth assertions from alor-sde-common.dtsi & DPU 13.0 INTF_1 map:
    static_assert(kMdssGicSpi == 83u && kMdssGicIntId == 115u, "MDSS GIC SPI 83 -> INTID 115");
    static_assert(kMdssHwIntrStatusOff == 0x00010u && kMdssIntrMdpBit == 0x1u, "MDSS HW_INTR_STATUS");
    static_assert(kIntf1TearIntrEnOff == 0x18f800u && kIntf1TearIntrStatOff == 0x18f804u &&
                  kIntf1TearIntrClrOff == 0x18f808u, "SM8845P INTF_1 TEAR IRQ offsets");
    static_assert(kIntf1TearIrqRdPtr == (1u << 2), "INTF_TEAR RD_PTR = BIT(2)");

    struct MockHw {
        uint32_t hwIntrStatus = 0u;
        uint32_t tearEn = 0x09u; // pre-existing unrelated bits (BIT(0) | BIT(3)) must be preserved
        uint32_t tearStat = 0u;
        uint32_t tearClrWrites = 0u;
        uint32_t lastTearClr = 0u;
        bool gicMasked = true;
        uint32_t maskCalls = 0u;
        uint32_t barriers = 0u;
        uint64_t clock = 1000000ULL;
        uint32_t cbCount = 0u;
    } hw;

    DpuVblankIo io = {
        &hw,
        [](void *c, uint32_t off) -> uint32_t {
            auto *m = static_cast<MockHw *>(c);
            if (off == kMdssHwIntrStatusOff) return m->hwIntrStatus;
            if (off == kIntf1TearIntrEnOff) return m->tearEn;
            if (off == kIntf1TearIntrStatOff) return m->tearStat;
            return 0u;
        },
        [](void *c, uint32_t off, uint32_t val) {
            auto *m = static_cast<MockHw *>(c);
            if (off == kIntf1TearIntrEnOff) {
                m->tearEn = val;
            } else if (off == kIntf1TearIntrClrOff) {
                m->tearClrWrites++;
                m->lastTearClr = val;
                m->tearStat &= ~val;
            }
        },
        [](void *c, bool masked) {
            auto *m = static_cast<MockHw *>(c);
            m->gicMasked = masked;
            m->maskCalls++;
        },
        [](void *c) -> uint64_t {
            return static_cast<MockHw *>(c)->clock;
        },
        [](void *c) {
            static_cast<MockHw *>(c)->barriers++;
        },
    };

    auto onVblank = [](void *ctx) {
        static_cast<MockHw *>(ctx)->cbCount++;
    };

    DpuVblankState st = {};
    vblankInit(&st, io);

    // 1. Before attach: register must fail, arm must not touch hardware registers.
    assert(vblankRegister(&st, onVblank, &hw) == -1);
    vblankArm(&st, true);
    assert(hw.tearEn == 0x09u && hw.gicMasked && hw.maskCalls == 0u);

    // 2. Attach & register: arm(true) sets only BIT(2) via RMW and unmasks GIC.
    st.attached = 1u;
    assert(vblankRegister(&st, onVblank, &hw) == 0);
    vblankArm(&st, true);
    assert(hw.tearEn == (0x09u | kIntf1TearIrqRdPtr));
    assert(!hw.gicMasked && hw.lastTearClr == kIntf1TearIrqRdPtr && hw.barriers >= 2u);

    // 3. Valid INTF_1 TEAR RD_PTR interrupt: clears only BIT(2), timestamps, invokes callback.
    hw.hwIntrStatus = kMdssIntrMdpBit | (1u << 4);
    hw.tearStat = kIntf1TearIrqRdPtr | kIntf1TearIrqWrPtr;
    hw.clock = 2500000ULL;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 1u);
    assert(st.irqCount == 1ULL && vblankLastAbs(&st) == 2500000ULL);
    assert(hw.lastTearClr == kIntf1TearIrqRdPtr);
    assert(hw.tearStat == kIntf1TearIrqWrPtr); // unrelated WR_PTR bit untouched
    assert(st.spuriousStreak == 0u);

    // 4. Non-MDP shared MDSS IRQ (e.g. DP hwirq 12 / DSI0 hwirq 4): must not clear TEAR or invoke callback.
    const uint32_t clrBefore = hw.tearClrWrites;
    hw.hwIntrStatus = (1u << 12) | (1u << 4);
    hw.tearStat = kIntf1TearIrqRdPtr;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 1u && hw.tearClrWrites == clrBefore);
    assert(st.nonMdpIrqs == 1u && st.spuriousTotal == 1u && st.spuriousStreak == 1u);

    // 5. Next valid RD_PTR resets spuriousStreak while preserving spuriousTotal.
    hw.hwIntrStatus = kMdssIntrMdpBit;
    hw.tearStat = kIntf1TearIrqRdPtr;
    hw.clock = 3333333ULL;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 2u && st.spuriousStreak == 0u && st.spuriousTotal == 1u);
    assert(vblankLastAbs(&st) == 3333333ULL);

    // 6. Suspend / Resume (DSI ULPS / panel sleep): suspends HW cleanly, defers arm(true), restores on resume.
    vblankSuspend(&st);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankArm(&st, true); // armed intent recorded, HW stays masked while suspended
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankResume(&st);
    assert(hw.tearEn == (0x09u | kIntf1TearIrqRdPtr) && !hw.gicMasked);

    // 7. Soft hot-toggle off/on (dpu vblank off / on) for A/B testing without reboot.
    vblankSetSoftEnable(&st, false);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankSetSoftEnable(&st, true);
    assert(hw.tearEn == (0x09u | kIntf1TearIrqRdPtr) && !hw.gicMasked);

    // 8. Late RD_PTR received while disarmed: clears pending, re-disables RD_PTR, no callback.
    vblankArm(&st, false);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    hw.hwIntrStatus = kMdssIntrMdpBit;
    hw.tearStat = kIntf1TearIrqRdPtr;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 2u && st.disarmedIrqs == 1u && hw.tearEn == 0x09u);

    // 9. Spurious storm guard trips at > kVblankMaxSpurious and latches faulted=1 permanently.
    vblankArm(&st, true);
    assert(!hw.gicMasked);
    hw.hwIntrStatus = kMdssIntrMdpBit;
    hw.tearStat = kIntf1TearIrqWrPtr; // MDP set, but no RD_PTR
    for (uint32_t i = 0; i <= kVblankMaxSpurious; ++i) {
        vblankHandleIrq(&st);
    }
    assert(st.faulted == 1u && hw.tearEn == 0x09u && hw.gicMasked);
    vblankArm(&st, true);
    vblankResume(&st);
    assert(hw.tearEn == 0x09u && hw.gicMasked); // faulted guard stays latched

    // 10. Wedge recovery predicate (retireSwap failure must clear transferred iff retirement is enabled).
    assert(!shouldReleaseWedgedSwap(false, false));
    assert(!shouldReleaseWedgedSwap(true, true));
    assert(shouldReleaseWedgedSwap(true, false));
}

int main() {
    testNativeBrightness();
    test_fps_modes_and_batches();
    test_ulps_helpers();
    testScreenOffPacing();
    test_dci_p3_edid_chromaticity();
    test_dpu_vblank_irq_state_machine();
    printf("display_host_test: ALL PASS (fps batches, DSI0 ULPS, DCI-P3 EDID, DPU13 VBlank IRQ)\n");
    return 0;
}
