// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mac host ASan+UBSan unit test for Opd2515FlashProto.h (PM8550 MVFlash 4-CH).
#include "../board/opd2515/package/Opd2515FlashProto.h"

#include <cstdio>
#include <cstdlib>

using namespace opd2515_flash;

static int gFail = 0;

#define EXPECT_EQ(a, b) do { \
    auto _a = (a); auto _b = (b); \
    if (_a != _b) { \
        std::fprintf(stderr, "FAIL %s:%d: %s (0x%llx) != %s (0x%llx)\n", \
            __FILE__, __LINE__, #a, (unsigned long long)_a, #b, (unsigned long long)_b); \
        ++gFail; \
    } \
} while (0)

#define EXPECT_TRUE(x) do { \
    if (!(x)) { \
        std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); \
        ++gFail; \
    } \
} while (0)

static void testStockAndroidTorchDiffVector() {
    // Stock Android live 0-01 0xee00..0xeeff diff:
    //   yellow:flash-0 brightness=32 / 255 * 300mA = 37mA across 2 channels (ch0 & ch3)
    //   Observed SPMI writes: 0x42=0x02, 0x45=0x02, 0x46=0x80, 0x4e=0x09
    const FlashIdentity id = { 0x01u, 0x18u, 0x07u };
    const FlashHealth ok = { 0x00u, 0x00u, 0x00u };

    EXPECT_TRUE(verifyIdentity(id));
    EXPECT_EQ(encodeCurrentCode(37u, 2u, kTorchStepUa), 0x02u);
    EXPECT_EQ(decodeTorchCurrentMa(0x02u, 2u), 30u);

    const TorchPlan p = buildTorchPlan(37u, 60u, false, true, id, ok);
    EXPECT_TRUE(p.enable);
    EXPECT_EQ(p.reason, kFlashOk);
    EXPECT_EQ(p.clampedMa, 37u);
    EXPECT_EQ(p.clampedTimeoutSec, 60u);
    EXPECT_EQ(p.itargetCode, 0x02u);
    EXPECT_EQ(p.iresOrMask, 0x09u);
    EXPECT_EQ(p.moduleEnVal, 0x80u);
    EXPECT_EQ(p.strobeSelVal, 0x01u);
    EXPECT_EQ(p.strobeCtrlVal, 0x09u);
}

static void testHardSafetyClampsAndLevels() {
    const FlashIdentity id = { 0x01u, 0x18u, 0x07u };
    const FlashHealth ok = { 0x00u, 0x00u, 0x00u };

    // Clamp excessive mA to kTorchHardCapMa (250 mA) and timeout to kTorchMaxSec (600 s).
    const TorchPlan pHi = buildTorchPlan(2000u, 9999u, false, true, id, ok);
    EXPECT_TRUE(pHi.enable);
    EXPECT_EQ(pHi.clampedMa, kTorchHardCapMa);
    EXPECT_EQ(pHi.clampedTimeoutSec, kTorchMaxSec);
    // 250 mA / 2 ch = 125 mA/ch -> (125001 / 5000) - 1 = 24 (0x18)
    EXPECT_EQ(pHi.itargetCode, 24u);

    // Clamp tiny non-zero mA up to kTorchMinOnMa (10 mA -> code 0 = 5 mA x 2 ch).
    const TorchPlan pLo = buildTorchPlan(1u, 0u, false, true, id, ok);
    EXPECT_TRUE(pLo.enable);
    EXPECT_EQ(pLo.clampedMa, kTorchMinOnMa);
    EXPECT_EQ(pLo.clampedTimeoutSec, kTorchDefaultSec);
    EXPECT_EQ(pLo.itargetCode, 0u);

    // Level presets
    EXPECT_EQ(levelToMa(0u), 0u);
    EXPECT_EQ(levelToMa(1u), 50u);
    EXPECT_EQ(levelToMa(2u), 100u);
    EXPECT_EQ(levelToMa(3u), 175u);
    EXPECT_EQ(levelToMa(4u), 250u);
    EXPECT_EQ(levelToMa(99u), 250u);
    EXPECT_EQ(maToNearestLevel(0u), 0u);
    EXPECT_EQ(maToNearestLevel(37u), 1u);
    EXPECT_EQ(maToNearestLevel(100u), 2u);
    EXPECT_EQ(maToNearestLevel(250u), 4u);
}

static void testFaultAndGuardrailRefusals() {
    const FlashIdentity id = { 0x01u, 0x18u, 0x07u };
    const FlashIdentity badId = { 0x01u, 0x10u, 0x13u }; // GPIO peripheral, not Flash
    const FlashHealth ok = { 0x00u, 0x00u, 0x00u };

    // Wrong EE owner -> refuse
    EXPECT_EQ(buildTorchPlan(50u, 30u, false, false, id, ok).reason, kFlashErrWrongOwner);
    // Wrong identity -> refuse
    EXPECT_EQ(buildTorchPlan(50u, 30u, false, true, badId, ok).reason, kFlashErrBadIdentity);
    // Display asleep -> refuse ON, allow OFF
    EXPECT_EQ(buildTorchPlan(50u, 30u, true, true, id, ok).reason, kFlashErrDisplaySleep);
    EXPECT_EQ(buildTorchPlan(0u, 0u, true, true, id, ok).reason, kFlashOk);

    // Thermal fault (STATUS2 bits [6:4]) -> hard refuse
    const FlashHealth therm = { 0x00u, 0x10u, 0x00u };
    EXPECT_EQ(buildTorchPlan(50u, 30u, false, true, id, therm).reason, kFlashErrThermFault);

    // LED0 open/short fault on ch0 (0x01) or ch3 (0x40) -> hard refuse; unrelated ch1 (0x04) allowed
    const FlashHealth ch0Fault = { 0x01u, 0x00u, 0x00u };
    const FlashHealth ch3Fault = { 0x40u, 0x00u, 0x00u };
    const FlashHealth ch1Only  = { 0x04u, 0x00u, 0x00u };
    EXPECT_EQ(buildTorchPlan(50u, 30u, false, true, id, ch0Fault).reason, kFlashErrLedFault);
    EXPECT_EQ(buildTorchPlan(50u, 30u, false, true, id, ch3Fault).reason, kFlashErrLedFault);
    EXPECT_EQ(buildTorchPlan(50u, 30u, false, true, id, ch1Only).reason, kFlashOk);

    // VPH droop -> refuse
    const FlashHealth droop = { 0x00u, 0x01u, 0x00u };
    EXPECT_EQ(buildTorchPlan(50u, 30u, false, true, id, droop).reason, kFlashErrVphDroop);

    // OTST warning -> allowed but derated to kTorchOtstCapMa (100 mA)
    const FlashHealth otst = { 0x00u, 0x02u, 0x00u };
    const TorchPlan pOtst = buildTorchPlan(250u, 60u, false, true, id, otst);
    EXPECT_TRUE(pOtst.enable);
    EXPECT_EQ(pOtst.clampedMa, kTorchOtstCapMa);
}

static void testOffWatchdogAndFlashTimer() {
    const FlashIdentity id = { 0x01u, 0x18u, 0x07u };
    const FlashHealth ok = { 0x00u, 0x00u, 0x00u };

    const TorchPlan pOff = buildTorchPlan(0u, 0u, false, true, id, ok);
    EXPECT_TRUE(!pOff.enable);
    EXPECT_EQ(pOff.moduleEnVal, 0x00u);
    EXPECT_EQ(pOff.strobeCtrlVal, 0x00u);
    EXPECT_EQ(pOff.itargetCode, 0x00u);
    EXPECT_TRUE(verifyOffReadback(0x00u, 0x00u));
    EXPECT_TRUE(!verifyOffReadback(0x80u, 0x00u));
    EXPECT_TRUE(!verifyOffReadback(0x00u, 0x09u));

    EXPECT_TRUE(!isWatchdogExpired(1000ULL, 1000ULL, 180u));
    EXPECT_TRUE(!isWatchdogExpired(180999ULL, 1000ULL, 180u));
    EXPECT_TRUE(isWatchdogExpired(181000ULL, 1000ULL, 180u));
    EXPECT_TRUE(isWatchdogExpired(1000ULL, 1000ULL, 0u));

    // Hardware flash safety timer encoding
    EXPECT_EQ(encodeFlashTimerReg(0u), 0x00u);
    EXPECT_EQ(encodeFlashTimerReg(10u), 0x80u);
    EXPECT_EQ(encodeFlashTimerReg(1280u), 0xffu);
    EXPECT_EQ(encodeFlashTimerReg(5000u), 0xffu);
}

// The PMIC takes no write for a while when the torch's time is over: the watchdog, which looks twice a second, goes on till the light is off.
static void testOffThatFails() {
    static const unsigned kDeaf[] = { 0u, 1u, 5u, 19u };
    for (const unsigned deaf : kDeaf) {
        uint8_t module = 0x80u, strobe = 0x09u;
        OffTries tries;
        bool on = true;
        uint32_t limitSec = 180u;
        unsigned made = 0u, lines = 0u;
        uint64_t ms = 1000ULL;
        for (; on && ms < 300000ULL; ms += 500ULL) {
            if (!isWatchdogExpired(ms, 1000ULL, limitSec)) continue;
            if (made++ >= deaf) module = strobe = 0x00u;
            on = tries.stillOn(module, strobe);
            limitSec = 0u;
            lines += tries.worthALine() ? 1u : 0u;
        }
        EXPECT_TRUE(!on && module == 0x00u);
        EXPECT_EQ(made, deaf + 1u);
        EXPECT_EQ(ms, 181500ULL + 500ULL * deaf);
        EXPECT_EQ(lines, deaf ? 2u : 1u);       // not one for each try
    }
    OffTries tries;
    EXPECT_TRUE(tries.stillOn(0xffu, 0xffu));   // it could not be asked
    EXPECT_TRUE(tries.stillOn(0x00u, 0x08u));   // one of the two LEDs
    EXPECT_TRUE(!tries.stillOn(0x00u, 0x00u));

    for (unsigned i = 0u; i < 19u; ++i) EXPECT_TRUE(tries.stillOn(0x80u, 0x09u));
    EXPECT_EQ(tries.pauseMs(), 500u);
    EXPECT_TRUE(tries.stillOn(0x80u, 0x09u));
    EXPECT_EQ(tries.pauseMs(), 5000u);          // a chip that does not answer for ten seconds
    EXPECT_TRUE(!tries.stillOn(0x00u, 0x00u));
    EXPECT_EQ(tries.pauseMs(), 500u);
}

// A torch and its watchdog, which looks twice a second, with the driver's own decisions.
struct Torch {
    TorchDark   dark;
    FlashHealth health = { 0x00u, 0x00u, 0x00u };
    bool        burns = false;
    uint64_t    ms = 1000ULL, onSinceMs = 0ULL;
    uint32_t    limitSec = 0u;

    FlashRejectReason on(uint32_t sec) {
        const FlashIdentity id = { 0x01u, 0x18u, 0x07u };
        const TorchPlan p = buildTorchPlan(100u, sec, dark.screenOff, true, id, health);
        if (p.enable) { burns = true; onSinceMs = ms; limitSec = p.clampedTimeoutSec; }
        return p.reason;
    }
    void screen(bool off)  { dark.screenOff = off; if (dark.goesOut(false)) burns = false; }
    void setting(bool on_) { dark.keepOn = on_;    if (dark.goesOut(false)) burns = false; }
    void deepSleep()       { if (dark.goesOut(true)) burns = false; }
    void coverCloses()     { if (dark.goesOut(true)) burns = false; screen(true); }
    void pass(uint32_t sec) {
        for (const uint64_t end = ms + sec * 1000ULL; ms < end; ms += 500ULL) {
            const bool faulty = (health.status2 & kSt2ThermMask) != 0u || hasLed0Fault(health.status1);
            if (burns && (isWatchdogExpired(ms, onSinceMs, limitSec) || faulty)) burns = false;
        }
    }
};

static void testTorchBehindADarkScreen() {
    // The power key: dark, lit, dark again (with torch.dark enabled). The light stays, and none of it makes the three minutes longer.
    Torch key;
    key.setting(true);
    EXPECT_EQ(key.on(0u), kFlashOk);
    key.pass(60u); key.screen(true);
    EXPECT_TRUE(key.burns);
    key.pass(60u); key.screen(false); key.pass(30u); key.screen(true);
    EXPECT_TRUE(key.burns);
    key.pass(29u);
    EXPECT_TRUE(key.burns);          // 179 s after it was switched on
    key.pass(2u);
    EXPECT_TRUE(!key.burns);
    EXPECT_EQ(key.on(0u), kFlashErrDisplaySleep);   // and nothing lights it in the dark
    key.screen(false);
    EXPECT_EQ(key.on(0u), kFlashOk);

    // Default off: as before, it goes out with the screen; also when the setting changes in the dark.
    Torch off;
    EXPECT_TRUE(!off.dark.keepOn);
    EXPECT_EQ(off.on(0u), kFlashOk);
    EXPECT_TRUE(off.burns);
    off.screen(true);
    EXPECT_TRUE(!off.burns);
    Torch changed;
    changed.setting(true);
    (void)changed.on(0u); changed.screen(true); changed.setting(false);
    EXPECT_TRUE(!changed.burns);

    // Heat (each of the three bits) and a broken LED put it out in the dark within a second.
    static const FlashHealth kBad[] = { { 0x00u, 0x10u, 0x00u }, { 0x00u, 0x20u, 0x00u }, { 0x00u, 0x40u, 0x00u }, { 0x01u, 0x00u, 0x00u }, { 0x80u, 0x00u, 0x00u } };
    for (const FlashHealth &bad : kBad) {
        Torch hot;
        hot.setting(true);
        (void)hot.on(0u); hot.screen(true); hot.pass(10u);
        EXPECT_TRUE(hot.burns);
        hot.health = bad;
        hot.pass(1u);
        EXPECT_TRUE(!hot.burns);
    }

    // A battery that sags: no new torch. One that burns keeps its limit, dark or lit, as before.
    Torch low;
    low.setting(true);
    (void)low.on(60u); low.screen(true);
    low.health.status2 = kSt2VphDroopMask;
    low.pass(59u);
    EXPECT_TRUE(low.burns);
    low.pass(2u);
    EXPECT_TRUE(!low.burns);
    low.screen(false);
    EXPECT_EQ(low.on(60u), kFlashErrVphDroop);

    // A deep sleep, with every state of screen and setting: always out.
    for (unsigned i = 0u; i < 4u; ++i) {
        Torch t;
        (void)t.on(kTorchMaxSec);
        t.dark.screenOff = (i & 1u) != 0u;
        t.dark.keepOn = (i & 2u) != 0u;
        t.deepSleep();
        EXPECT_TRUE(!t.burns);
        // The cover closes on it, also behind a screen that the power key had made dark before.
        Torch c;
        (void)c.on(kTorchMaxSec);
        c.dark.screenOff = (i & 1u) != 0u;
        c.dark.keepOn = (i & 2u) != 0u;
        c.coverCloses();
        EXPECT_TRUE(!c.burns);
        EXPECT_EQ(c.on(0u), kFlashErrDisplaySleep);
    }
}

int main() {
    testOffThatFails();
    testStockAndroidTorchDiffVector();
    testHardSafetyClampsAndLevels();
    testFaultAndGuardrailRefusals();
    testOffWatchdogAndFlashTimer();
    testTorchBehindADarkScreen();
    if (gFail != 0) {
        std::fprintf(stderr, "flash_host_test: %d failure(s)\n", gFail);
        return 1;
    }
    std::printf("flash_host_test: ALL 5 SUITES PASSED (PM8550 MVFlash 4-CH E3 verified)\n");
    return 0;
}
