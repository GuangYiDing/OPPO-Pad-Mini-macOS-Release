// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Gate C host unit test (ASan+UBSan) for tools/tablet/opd-brightd/opd-brightd-core.h.

#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>

#include "../tools/tablet/opd-brightd/opd-brightd-core.h"

namespace {

static bool nearEq(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

static void testDifferentEnergyModesAcrossUnplugReplug() {
    const float emptyPrefs[3] = {OPD_BRIGHT_UNSET, OPD_BRIGHT_UNSET, OPD_BRIGHT_UNSET};
    OpdBrightState st{};
    opdBrightInit(&st, emptyPrefs, -1);

    float apply = -1.0f;
    assert(!opdBrightOnEnvironment(&st, OPD_ENERGY_MODE_HIGH, /*ac=*/1, /*reduce=*/0, 0.7475445f, 1000ULL, &apply));
    assert(nearEq(st.saved[OPD_ENERGY_MODE_HIGH], 0.7475445f));

    bool armCommit = false;
    assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_HIGH, 1, 0, 0.68f, 4970ULL, &apply, &armCommit));
    assert(armCommit && st.pendingValid);

    assert(opdBrightOnEnvironment(&st, OPD_ENERGY_MODE_AUTO, /*ac=*/0, /*reduce=*/1, 0.65f, 5000ULL, &apply));
    assert(nearEq(st.saved[OPD_ENERGY_MODE_HIGH], 0.7475445f));
    assert(!st.pendingValid);
    const float autoSeeded = apply;
    assert(nearEq(autoSeeded, 0.7475445f - 0.12f));

    assert(opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_AUTO, 0, 1, 0.50f, 6270ULL, &apply, &armCommit));
    assert(!armCommit && nearEq(apply, autoSeeded));

    assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_AUTO, 0, 1, 0.55f, 8000ULL, &apply, &armCommit));
    opdBrightCommitPendingIfDue(&st, 8100ULL);
    assert(st.pendingValid && nearEq(st.saved[OPD_ENERGY_MODE_AUTO], autoSeeded));
    // [D2-1] Early timer wakeup before 450 ms must compute remaining delay (> 0) so timer re-arms:
    assert(opdBrightPendingRemainingMs(&st, 8100ULL) == (450ULL - 100ULL + 25ULL));
    opdBrightCommitPendingIfDue(&st, 8500ULL);
    assert(!st.pendingValid && opdBrightPendingRemainingMs(&st, 8500ULL) == 0ULL);
    assert(nearEq(st.saved[OPD_ENERGY_MODE_AUTO], 0.55f));

    assert(opdBrightOnEnvironment(&st, OPD_ENERGY_MODE_HIGH, /*ac=*/1, /*reduce=*/0, 0.6225445f, 12000ULL, &apply));
    assert(nearEq(apply, 0.7475445f));
    assert(opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_HIGH, 1, 0, 0.6225445f, 12300ULL, &apply, &armCommit));
    assert(nearEq(apply, 0.7475445f));

    assert(opdBrightOnEnvironment(&st, OPD_ENERGY_MODE_AUTO, /*ac=*/0, /*reduce=*/1, 0.50f, 20000ULL, &apply));
    assert(nearEq(apply, 0.55f));
}

static void testSettledEditPreservedAcrossTimerLeewayBeforeEarlyRampTick() {
    const float persisted[3] = {0.55f, 0.40f, 0.70f};
    OpdBrightState st{};
    opdBrightInit(&st, persisted, OPD_ENERGY_MODE_HIGH);

    float apply = -1.0f;
    bool armCommit = false;
    assert(!opdBrightOnEnvironment(&st, OPD_ENERGY_MODE_HIGH, 1, 0, 0.70f, 1000ULL, &apply));
    assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_HIGH, 1, 0, 0.90f, 2000ULL, &apply, &armCommit));
    assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_HIGH, 1, 0, 0.82f, 2460ULL, &apply, &armCommit));
    assert(nearEq(st.saved[OPD_ENERGY_MODE_HIGH], 0.90f));
    assert(opdBrightOnEnvironment(&st, OPD_ENERGY_MODE_AUTO, 0, 1, 0.75f, 2475ULL, &apply));
    assert(nearEq(apply, 0.55f) && nearEq(st.saved[OPD_ENERGY_MODE_HIGH], 0.90f));
}

static void testGuardExpiryInvarianceScreenOffForceWakeAnd60HzBackoffGate() {
    bool screenOff = true;
    assert(opdBrightParseScreenOffStatus("enable=0 screenOff=0 epoch=5 lastWakeAge=54033", &screenOff) && !screenOff);
    assert(opdBrightParseScreenOffStatus("enable=1 screenOff=1 epoch=6 lastWakeAge=0", &screenOff) && screenOff);
    assert(!opdBrightParseScreenOffStatus("enable=0 fake_screenOff=1 screenOff=bad", &screenOff));

    // [OPEN-1] Observer-to-display matching rejects NULL display, wrong display, and 64-bit state pointers:
    assert(opdBrightObserverMatchesDisplay(static_cast<uintptr_t>(1u), 1u));
    assert(!opdBrightObserverMatchesDisplay(static_cast<uintptr_t>(0u), 0u));
    assert(!opdBrightObserverMatchesDisplay(static_cast<uintptr_t>(2u), 1u));
    assert(!opdBrightObserverMatchesDisplay(reinterpret_cast<uintptr_t>(&screenOff), 1u));
    assert(!opdBrightObserverMatchesDisplay((1ULL << 32) | 1ULL, 1u));

    const float persisted[3] = {0.55f, 0.35f, 0.85f};
    OpdBrightState st{};
    opdBrightInitEx(&st, persisted, OPD_ENERGY_MODE_HIGH, /*lastAC=*/1, /*lastReduce=*/0);

    float apply = -1.0f;
    bool forceHw = false;
    bool armCommit = false;
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.85f, 1000ULL, &apply, &forceHw));

    assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_HIGH, 1, 0, 0.10f, 1900ULL, &apply, &armCommit));
    opdBrightOnDisplayInactive(&st, 1950ULL);
    assert(!st.pendingValid && nearEq(st.saved[OPD_ENERGY_MODE_HIGH], 0.85f));

    // Hardware screenOff=1 (`displayActive=false`) unplugs to AUTO (0.55f) -> wakes with `forceHw == true`:
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_AUTO, 0, 1, false, -1.0f, 5000ULL, &apply, &forceHw));
    assert(st.deferredApplyPending && st.unappliedRestore);
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_AUTO, 0, 1, true, 0.55f, 5170ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.55f));
    opdBrightNoteApplySucceeded(&st);
    assert(!st.unappliedRestore);
    assert(std::fabs(opdBrightNudgeTarget(0.55f) - 0.55f) > OPD_BRIGHT_EPS);

    // Mid-ramp screen-off (`nowMs = 5500 < guardUntilMs = 6770`) promotes active guard to deferredApplyPending:
    assert(st.guardActive);
    opdBrightOnDisplayInactive(&st, 5500ULL);
    assert(!st.guardActive && st.deferredApplyPending && st.unappliedRestore);
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_AUTO, 0, 1, true, 0.55f, 7000ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.55f));
    opdBrightNoteApplySucceeded(&st);
    assert(!st.unappliedRestore);

    // Time-advance invariance PAST `guardUntilMs` (7000 + 1600 = 8600 ms) with ZERO slider events:
    opdBrightOnDisplayInactive(&st, 60000ULL);
    assert(!st.guardActive && !st.deferredApplyPending && !st.unappliedRestore);
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_AUTO, 0, 1, true, 0.55f, 70000ULL, &apply, &forceHw));
    assert(!st.guardActive && !forceHw);

    // 60 Hz ramp notifications interleaved during exponential retry backoff MUST NOT burn retry budget
    // early or overwrite `saved[mode]`:
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.55f, 80000ULL, &apply, &forceHw));
    assert(nearEq(apply, 0.85f));
    uint64_t delayMs = 0ULL;
    const uint64_t expectedDelays[5] = {250ULL, 500ULL, 1000ULL, 2000ULL, 4000ULL};
    uint64_t t = 80000ULL;
    for (uint32_t i = 0; i < OPD_BRIGHT_MAX_APPLY_RETRIES; ++i) {
        assert(opdBrightNoteApplyFailed(&st, t, &delayMs));
        assert(delayMs == expectedDelays[i] && st.unappliedRestore);
        for (uint64_t tick = 16ULL; tick < delayMs && tick <= 160ULL; tick += 16ULL) {
            assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_HIGH, 1, 0, 0.50f, t + tick, &apply, &armCommit));
            assert(!armCommit && !st.pendingValid && st.applyFailures == (i + 1u) && st.deferredApplyPending);
        }
        assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.50f, t + delayMs - 1ULL, &apply, &forceHw));
        t += delayMs;
        assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.50f, t, &apply, &forceHw));
        assert(nearEq(apply, 0.85f) && nearEq(st.saved[OPD_ENERGY_MODE_HIGH], 0.85f));
    }
    // 6th failure hits cap -> yields cleanly (`unappliedRestore` stays true for later wake/restart recovery)
    // and unlocks user slider edits while awake:
    assert(!opdBrightNoteApplyFailed(&st, t, &delayMs));
    assert(delayMs == 0ULL && !st.deferredApplyPending && !st.guardActive && st.unappliedRestore);

    // [OPEN-3] If display goes inactive -> wakes (or `opdBrightOnWakeOrServiceReady` fires) BEFORE any user
    // slider edit, `unappliedRestore == true` MUST re-promote to `deferredApplyPending` and force-restore `0.85f`!
    OpdBrightState wakeAfterExhaust = st;
    opdBrightOnDisplayInactive(&wakeAfterExhaust, t + 200ULL);
    assert(wakeAfterExhaust.deferredApplyPending && wakeAfterExhaust.unappliedRestore);
    opdBrightOnWakeOrServiceReady(&wakeAfterExhaust);
    assert(wakeAfterExhaust.applyFailures == 0u && wakeAfterExhaust.deferredApplyPending);
    assert(opdBrightOnEnvironmentExWithForce(&wakeAfterExhaust, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.50f, t + 400ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.85f));
    opdBrightNoteApplySucceeded(&wakeAfterExhaust);
    assert(!wakeAfterExhaust.unappliedRestore);

    // [OPEN-3] Direct wake/service-ready recovery without intervening `opdBrightOnDisplayInactive` also restores:
    OpdBrightState svcReadyAfterExhaust = st;
    opdBrightOnWakeOrServiceReady(&svcReadyAfterExhaust);
    assert(svcReadyAfterExhaust.applyFailures == 0u && svcReadyAfterExhaust.deferredApplyPending);
    assert(opdBrightOnEnvironmentExWithForce(&svcReadyAfterExhaust, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.50f, t + 400ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.85f));

    // Meanwhile, if display stayed continuously awake and user dragged slider, slider edit commits and clears `unappliedRestore`:
    assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_HIGH, 1, 0, 0.72f, t + 500ULL, &apply, &armCommit));
    assert(armCommit && st.pendingValid);
    opdBrightCommitPendingIfDue(&st, t + 1000ULL);
    assert(!st.pendingValid && !st.unappliedRestore && nearEq(st.saved[OPD_ENERGY_MODE_HIGH], 0.72f));
}

static void testDisplayReconfigFpsSwitchGuardAndPost800msForceResync() {
    // [OPEN-2] Refresh-rate switch (`setDigitalOutMode()`):
    // 1. CoreBrightness emits transient ~0.6225445f (200-nit) SDR reset without user slider movement.
    // 2. Kernel `Opd2515Backlight` drops hardware writes for `kFpsSwitchGuardNs = 800 ms`.
    // Verify `opdBrightOnDisplayReconfig` blocks 0.6225445f from corrupting `saved[mode]` AND
    // force-nudges hardware past 800 ms even when an Energy Mode switch coincided with the 800 ms window.
    const float persisted[3] = {0.80f, 0.42f, 0.92f};
    OpdBrightState st{};
    opdBrightInitEx(&st, persisted, OPD_ENERGY_MODE_AUTO, /*lastAC=*/0, /*lastReduce=*/1);

    float apply = -1.0f;
    bool forceHw = false;
    bool armCommit = false;
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_AUTO, 0, 1, true, 0.80f, 1000ULL, &apply, &forceHw));

    // Unsettled tick right before BeginConfiguration is discarded rather than committed:
    assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_AUTO, 0, 1, 0.63f, 1980ULL, &apply, &armCommit));
    assert(st.pendingValid);
    opdBrightOnDisplayReconfig(&st, /*isBeginConfig=*/true, /*displayActive=*/true, 2000ULL);
    assert(!st.pendingValid && st.guardActive && !st.fpsResyncPending);

    // Transient 0.6225445f during BeginConfiguration -> EndConfiguration is overridden, never saved:
    assert(opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_AUTO, 0, 1, 0.6225445f, 2020ULL, &apply, &armCommit));
    assert(!armCommit && !st.pendingValid && nearEq(apply, 0.80f) && nearEq(st.saved[OPD_ENERGY_MODE_AUTO], 0.80f));

    // EndConfiguration (`kCGDisplaySetModeFlag`) at t = 2050 ms records `fpsGuardUntilMs = 2950 ms`
    // WITHOUT scheduling an unconditional `+900 ms` `forceHardwareWrite` (preserving `tcs3720` ALS):
    opdBrightOnDisplayReconfig(&st, /*isBeginConfig=*/false, /*displayActive=*/true, 2050ULL);
    assert(st.guardActive && !st.fpsResyncPending && st.fpsGuardUntilMs == 2950ULL && !st.unappliedRestore);

    // Post-reconfig transient 0.6225445f at t = 2120 ms is overridden cleanly without latching `+900 ms` nudge:
    assert(opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_AUTO, 0, 1, 0.6225445f, 2120ULL, &apply, &armCommit));
    assert(!armCommit && !st.pendingValid && nearEq(apply, 0.80f) && nearEq(st.saved[OPD_ENERGY_MODE_AUTO], 0.80f));
    assert(!st.fpsResyncPending);

    // Coincident Energy Mode switch AUTO -> LOW (`0.42f`) at t = 2200 ms (inside `fpsGuardUntilMs = 2950 ms`!):
    // Software brightness reads `0.42f` afterwards while hardware write was ignored by kernel -> latches `fpsResyncPending`!
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_LOW, 0, 1, true, 0.80f, 2200ULL, &apply, &forceHw));
    assert(!forceHw && nearEq(apply, 0.42f) && st.fpsResyncPending && st.fpsResyncAfterMs == 2950ULL);
    opdBrightNoteApplySucceeded(&st);
    assert(st.unappliedRestore); // still true until post-800ms hardware resync completes!

    // Before 2950 ms (at t = 2600 ms, software liveBrightness already 0.42f), resync waits for kernel guard expiry:
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_LOW, 0, 1, true, 0.42f, 2600ULL, &apply, &forceHw));
    assert(st.fpsResyncPending);

    // At t = 3000 ms (>= 2950 ms, past kernel's 800 ms FPS guard), `guard-verify` emits `forceHw = true` for `0.42f`!
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_LOW, 0, 1, true, 0.42f, 3000ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.42f) && !st.fpsResyncPending);
    opdBrightNoteApplySucceeded(&st);
    assert(!st.unappliedRestore);

    // [OPEN-2] Pure 90-degree IMU screen rotation (`kCGDisplaySetModeFlag`, after prior transition guard
    // expired at 2200 + OPD_BRIGHT_RAMP_GUARD_MS; e.g. with `tcs3720` ALS ON in dark room at 5% physical
    // brightness while slider `saved[LOW] = 0.42f`) with NO mode/power transition:
    // MUST emit ZERO `+900 ms` `forceHardwareWrite` nudges, MUST survive a follow-up external-display
    // `!affectsPanel` origin realignment (`DesktopShapeChanged`), and MUST NOT promote on screen-off!
    opdBrightOnDisplayReconfigEx(&st, OPD_BRIGHT_CG_BEGIN_CONFIG_FLAG, /*displayActive=*/true, 4800ULL);
    opdBrightOnDisplayReconfigEx(&st, OPD_BRIGHT_CG_SET_MODE_FLAG, /*displayActive=*/true, 4840ULL);
    const uint64_t expectedPanelGuardEnd = 4840ULL + OPD_BRIGHT_RAMP_GUARD_MS;
    assert(st.guardActive && st.panelReconfigGuardUntilMs == expectedPanelGuardEnd &&
           st.transitionGuardUntilMs == 0ULL && !st.fpsResyncPending);
    // Follow-up external-display origin adjustment (`BeginConfiguration` -> `DesktopShapeChanged` `!affectsPanel`)
    // 30 ms later MUST NOT cancel `panelReconfigGuardUntilMs`, so late `0.6225445f` reset is STILL caught:
    opdBrightOnDisplayReconfigEx(&st, OPD_BRIGHT_CG_BEGIN_CONFIG_FLAG, /*displayActive=*/true, 4870ULL);
    opdBrightOnDisplayReconfigEx(&st, OPD_BRIGHT_CG_DESKTOP_SHAPE_FLAG | (1u << 1), /*displayActive=*/true, 4890ULL);
    assert(st.guardActive && st.guardUntilMs == expectedPanelGuardEnd && st.beginSpeculativeUntilMs == 0ULL);
    assert(opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_LOW, 0, 1, 0.6225445f, 4950ULL, &apply, &armCommit));
    assert(!armCommit && !st.pendingValid && nearEq(apply, 0.42f) && nearEq(st.saved[OPD_ENERGY_MODE_LOW], 0.42f));
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_LOW, 0, 1, true, 0.42f, 5800ULL, &apply, &forceHw));
    assert(!forceHw && !st.fpsResyncPending);
    // Locking screen during a reconfig-only guard drops `panelReconfigGuardUntilMs` without forcing a wake write:
    opdBrightOnDisplayInactive(&st, 5850ULL);
    assert(!st.guardActive && !st.deferredApplyPending && !st.unappliedRestore);

    // [OPEN-1] Standalone external USB-C/DP monitor hotplug / arrangement / refresh-rate change broadcasts
    // `BeginConfiguration` followed by `kCGDisplayDesktopShapeChangedFlag` (or `0` / `Moved` / `SetMain`,
    // WITHOUT `OPD_BRIGHT_CG_PANEL_RECONFIG_MASK`) onto built-in `display = 1u`:
    // MUST release `beginSpeculativeUntilMs` immediately on completion so built-in slider is NEVER locked out!
    opdBrightOnDisplayReconfigEx(&st, OPD_BRIGHT_CG_BEGIN_CONFIG_FLAG, /*displayActive=*/true, 5900ULL);
    assert(st.guardActive && st.beginSpeculativeUntilMs > 5900ULL && st.panelReconfigGuardUntilMs == 0ULL);
    opdBrightOnDisplayReconfigEx(&st, OPD_BRIGHT_CG_DESKTOP_SHAPE_FLAG | (1u << 1) | (1u << 2), /*displayActive=*/true, 5930ULL);
    assert(!st.guardActive && st.beginSpeculativeUntilMs == 0ULL && !st.fpsResyncPending);
    assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_LOW, 0, 1, 0.50f, 5950ULL, &apply, &armCommit));
    assert(armCommit && st.pendingValid);
    st.pendingValid = false;

    // Scenario A: Real mode transition (`LOW -> HIGH`, 0.92f) right before momentarily blanked reconfig:
    // `BeginConfiguration` (`displayActive = false`) promotes real transition guard to `deferredApplyPending = true`,
    // and `EndConfiguration` (`kCGDisplaySetModeFlag`, `displayActive = true`) + immediate sync at t = 6050 ms
    // latches `fpsResyncPending` until `t >= 6950 ms`!
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.42f, 5980ULL, &apply, &forceHw));
    opdBrightNoteApplySucceeded(&st);
    assert(st.guardActive && st.transitionGuardUntilMs > 5980ULL);
    opdBrightOnDisplayReconfig(&st, /*isBeginConfig=*/true, /*displayActive=*/false, 6000ULL);
    assert(st.deferredApplyPending);
    opdBrightOnDisplayReconfig(&st, /*isBeginConfig=*/false, /*displayActive=*/true, 6050ULL);
    assert(st.fpsGuardUntilMs == 6950ULL);
    // Immediate post-reconfig sync services `deferredApplyPending` at t = 6050 ms (inside 800 ms kernel guard):
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.92f, 6050ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.92f) && st.fpsResyncPending && st.fpsResyncAfterMs == 6950ULL);
    opdBrightNoteApplySucceeded(&st);
    assert(st.fpsResyncPending && st.unappliedRestore);
    // Transient apply failure + retry at t = 6370 ms (< 6950 ms) ALSO preserves `fpsResyncPending`:
    uint64_t retryDelay = 0ULL;
    assert(opdBrightNoteApplyFailed(&st, 6120ULL, &retryDelay) && retryDelay == 250ULL);
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.92f, 6370ULL, &apply, &forceHw));
    opdBrightNoteApplySucceeded(&st);
    assert(st.fpsResyncPending && st.unappliedRestore);
    // At t = 6960 ms (>= 6950 ms), post-800ms hardware resync executes and finally clears `fpsResyncPending`:
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.92f, 6960ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.92f) && !st.fpsResyncPending);
    opdBrightNoteApplySucceeded(&st);
    assert(!st.unappliedRestore);

    // Scenario B: Real transition (`HIGH -> LOW`) while blanked during `EndConfiguration` (`t = 8050 ms`),
    // followed by unblanking 120 ms later (`t = 8170 < 8950`): `fpsResyncPending` survives until `t >= 8950`!
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_LOW, 0, 1, false, -1.0f, 8020ULL, &apply, &forceHw));
    assert(st.deferredApplyPending);
    opdBrightOnDisplayReconfig(&st, /*isBeginConfig=*/false, /*displayActive=*/false, 8050ULL);
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_LOW, 0, 1, false, -1.0f, 8050ULL, &apply, &forceHw));
    assert(st.fpsGuardUntilMs == 8950ULL && st.deferredApplyPending);
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_LOW, 0, 1, true, 0.42f, 8170ULL, &apply, &forceHw));
    opdBrightNoteApplySucceeded(&st);
    assert(st.fpsResyncPending && st.fpsResyncAfterMs == 8950ULL);
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_LOW, 0, 1, true, 0.42f, 8960ULL, &apply, &forceHw));
    assert(forceHw && !st.fpsResyncPending);
    opdBrightNoteApplySucceeded(&st);
    assert(!st.unappliedRestore);

    // [OPEN-3] Retry-budget exhaustion (6th failure) overlapping `fpsGuardUntilMs` MUST clear `fpsResyncPending`
    // so Step 7 never fires an un-budgeted 7th apply or a spurious nudge after a committed user slider edit:
    opdBrightOnDisplayReconfigEx(&st, OPD_BRIGHT_CG_SET_MODE_FLAG, /*displayActive=*/true, 10000ULL);
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.42f, 10050ULL, &apply, &forceHw));
    assert(st.fpsResyncPending);
    uint64_t tFail = 10050ULL;
    for (uint32_t i = 0; i < OPD_BRIGHT_MAX_APPLY_RETRIES; ++i) {
        assert(opdBrightNoteApplyFailed(&st, tFail, &retryDelay));
        tFail += 10ULL; // simulate clock while testing exhaustion branch inside `< 10900 ms`
    }
    assert(!opdBrightNoteApplyFailed(&st, tFail, &retryDelay));
    assert(!st.deferredApplyPending && !st.fpsResyncPending && st.unappliedRestore);
    // Past `fpsGuardUntilMs` (`11000 >= 10900`), Step 7 MUST NOT fire an un-budgeted 7th apply:
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.42f, 11000ULL, &apply, &forceHw));
    // And a settled user slider commit also clears any `fpsResyncPending` and `unappliedRestore`:
    st.fpsResyncPending = true;
    st.fpsResyncAfterMs = 13000ULL;
    assert(!opdBrightOnBrightnessChanged(&st, OPD_ENERGY_MODE_HIGH, 1, 0, 0.77f, 12000ULL, &apply, &armCommit));
    opdBrightCommitPendingIfDue(&st, 12500ULL);
    assert(!st.fpsResyncPending && !st.unappliedRestore && nearEq(st.saved[OPD_ENERGY_MODE_HIGH], 0.77f));
}

static void testCoincidentWakeWithPlugOrModeChangeAndMultiDisplayPanelSelection() {
    // [OPEN-2] Screen wake coinciding with charger plug/unplug (`powerOrReduceChanged`) or `modeChanged`
    // while `deferredApplyPending == true` MUST force hardware write even when software `liveBrightness == target`!
    const float persisted[3] = {0.50f, 0.38f, 0.85f};
    OpdBrightState st{};
    opdBrightInitEx(&st, persisted, OPD_ENERGY_MODE_AUTO, /*lastAC=*/0, /*lastReduce=*/1);

    float apply = -1.0f;
    bool forceHw = false;
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_AUTO, 0, 1, true, 0.50f, 1000ULL, &apply, &forceHw));

    // Mid-ramp screen-off latches `deferredApplyPending = true` (hardware stuck at 85%, software already at 0.50f):
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_AUTO, 1, 0, true, 0.85f, 2000ULL, &apply, &forceHw));
    opdBrightNoteApplySucceeded(&st);
    opdBrightOnDisplayInactive(&st, 2100ULL);
    assert(st.deferredApplyPending);
    assert(!opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_AUTO, 0, 1, /*displayActive=*/false, -1.0f, 2500ULL, &apply, &forceHw));
    assert(st.deferredApplyPending);

    // Plugging in USB-C cable simultaneously flips `ac: 0 -> 1` (same AUTO mode!) AND wakes display (`liveBrightness == 0.50f == target`):
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_AUTO, /*ac=*/1, /*reduce=*/0, /*displayActive=*/true, 0.50f, 3000ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.50f));
    opdBrightNoteApplySucceeded(&st);

    // Likewise, waking simultaneously with `modeChanged` (`AUTO -> HIGH`, software `liveBrightness` already `0.85f`):
    opdBrightOnDisplayInactive(&st, 3100ULL);
    assert(st.deferredApplyPending);
    assert(opdBrightOnEnvironmentExWithForce(&st, OPD_ENERGY_MODE_HIGH, /*ac=*/1, /*reduce=*/0, /*displayActive=*/true, 0.85f, 4000ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.85f));
    opdBrightNoteApplySucceeded(&st);

    // [OPEN-4] Multi-display panel selection (`0x0610:0x2515` + builtin) & external-display reconfig filtering:
    const OpdBrightDisplayDesc panel   = {1u, 0x0610u, 0x2515u, true};
    const OpdBrightDisplayDesc copy    = {4u, 0x0610u, 0x2515u, false};
    const OpdBrightDisplayDesc older   = {1u, 0x0610u, 0x0000u, true};
    const OpdBrightDisplayDesc monitor = {2u, 0x10acu, 0xa0c7u, false};
    const OpdBrightDisplayDesc flagged = {2u, 0x10acu, 0xa0c7u, true};
    const OpdBrightDisplayDesc appleEx = {3u, 0x0610u, 0xae3fu, false};

    assert(opdBrightSelectTargetDisplay(&panel, 1u) == 1u);
    const OpdBrightDisplayDesc monAndPanel[2] = {monitor, panel};
    assert(opdBrightSelectTargetDisplay(monAndPanel, 2u) == 1u);
    const OpdBrightDisplayDesc appleAndPanel[2] = {appleEx, panel};
    assert(opdBrightSelectTargetDisplay(appleAndPanel, 2u) == 1u);
    const OpdBrightDisplayDesc flaggedAndPanel[2] = {flagged, panel};
    assert(opdBrightSelectTargetDisplay(flaggedAndPanel, 2u) == 1u);
    const OpdBrightDisplayDesc monAndOlder[2] = {monitor, older};
    assert(opdBrightSelectTargetDisplay(monAndOlder, 2u) == 1u);
    const OpdBrightDisplayDesc monAndCopy[2] = {monitor, copy};
    assert(opdBrightSelectTargetDisplay(monAndCopy, 2u) == 4u);
    assert(opdBrightSelectTargetDisplay(&monitor, 1u) == 0u);
    assert(opdBrightSelectTargetDisplay(nullptr, 0u) == 0u);

    // External monitor (`2u`) is always ignored; when physical `1u` (`isBuiltin=true`) and virtual copy `4u`
    // (`isBuiltin=false`) are BOTH online (`resolved=1u`), sibling `4u` callbacks are ignored so `4u`'s
    // `!affectsPanel` completion cannot cancel `1u`'s `inReconfigBegin` / `fpsResyncPending`, while physical
    // `1u` passes even during `4u -> 1u` BeginConfiguration (`resolved=4u`):
    assert(!opdBrightIsPanelDisplay(&monitor));
    assert(!opdBrightIsPanelDisplay(&appleEx));
    assert(opdBrightIsPanelDisplay(&panel));
    assert(opdBrightIsPanelDisplay(&copy));
    assert(opdBrightIsPanelDisplay(&older));
    assert(!opdBrightShouldHandleDisplayReconfigEx(2u, opdBrightIsPanelDisplay(&monitor), monitor.isBuiltin, /*resolved=*/1u, /*registered=*/1u));
    assert(!opdBrightShouldHandleDisplayReconfigEx(2u, opdBrightIsPanelDisplay(&monitor), monitor.isBuiltin, /*resolved=*/0u, /*registered=*/0u));
    assert(!opdBrightShouldHandleDisplayReconfigEx(0u, false, false, /*resolved=*/1u, /*registered=*/1u));
    assert(opdBrightShouldHandleDisplayReconfigEx(1u, opdBrightIsPanelDisplay(&panel), panel.isBuiltin, /*resolved=*/1u, /*registered=*/1u));
    assert(opdBrightShouldHandleDisplayReconfigEx(1u, opdBrightIsPanelDisplay(&panel), panel.isBuiltin, /*resolved=*/4u, /*registered=*/4u));
    assert(opdBrightShouldHandleDisplayReconfigEx(1u, opdBrightIsPanelDisplay(&panel), panel.isBuiltin, /*resolved=*/0u, /*registered=*/1u));
    assert(!opdBrightShouldHandleDisplayReconfigEx(4u, opdBrightIsPanelDisplay(&copy), copy.isBuiltin, /*resolved=*/1u, /*registered=*/1u));
    assert(!opdBrightShouldHandleDisplayReconfigEx(4u, opdBrightIsPanelDisplay(&copy), copy.isBuiltin, /*resolved=*/1u, /*registered=*/4u));
    assert(opdBrightShouldHandleDisplayReconfigEx(4u, opdBrightIsPanelDisplay(&copy), copy.isBuiltin, /*resolved=*/4u, /*registered=*/4u));
    assert(opdBrightShouldHandleDisplayReconfigEx(4u, opdBrightIsPanelDisplay(&copy), copy.isBuiltin, /*resolved=*/0u, /*registered=*/4u));
}

static void testDeferredPendingSurvivesSameBootDaemonRespawnAndFailedApply() {
    // [OPEN-3] Same-boot daemon restart while `deferredApplyPending / unappliedRestore == true`
    // MUST restore `saved[mode]` instead of adopting CoreBrightness's `0.50f` / `0.6225445f` snap!
    const float persisted[3] = {0.80f, 0.40f, 0.88f};
    float apply = -1.0f;
    bool forceHw = false;

    // Scenario A: Screen off (`displayActive = false`), unplug HIGH (0.88f) -> AUTO (0.80f), then
    // daemon restarts in the SAME boot (`isNewBootSession = false`) before display wakes at 0.50f:
    OpdBrightState preRestart{};
    opdBrightInitBootEx(&preRestart, persisted, OPD_ENERGY_MODE_HIGH, 1, 0, /*isNewBoot=*/false, /*lastDeferred=*/false);
    assert(!opdBrightOnEnvironmentExWithForce(&preRestart, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.88f, 1000ULL, &apply, &forceHw));
    assert(!opdBrightOnEnvironmentExWithForce(&preRestart, OPD_ENERGY_MODE_AUTO, 0, 1, /*displayActive=*/false, -1.0f, 2000ULL, &apply, &forceHw));
    assert(preRestart.deferredApplyPending && preRestart.unappliedRestore);

    // Respawned process loads `lastMode=AUTO, lastAC=0, lastReduce=1, isNewBoot=false, lastDeferred=true`:
    OpdBrightState postRestart{};
    opdBrightInitBootEx(&postRestart, preRestart.saved,
                        preRestart.lastPersistedMode, preRestart.lastPersistedAC, preRestart.lastPersistedReduce,
                        /*isNewBoot=*/false, /*lastDeferred=*/preRestart.unappliedRestore);
    // Display wakes with CoreBrightness snapped to `0.50f`: MUST restore `0.80f` with `forceHw = true`!
    assert(opdBrightOnEnvironmentExWithForce(&postRestart, OPD_ENERGY_MODE_AUTO, 0, 1, /*displayActive=*/true, 0.50f, 3000ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.80f) && nearEq(postRestart.saved[OPD_ENERGY_MODE_AUTO], 0.80f));
    opdBrightNoteApplySucceeded(&postRestart);
    assert(!postRestart.unappliedRestore);

    // Scenario B: Display active, unplug HIGH -> AUTO (0.80f), `applyBrightness` fails (`applyFailures = 1`),
    // and daemon restarts before retry timer fires:
    OpdBrightState failRun{};
    opdBrightInitBootEx(&failRun, persisted, OPD_ENERGY_MODE_HIGH, 1, 0, false, false);
    assert(!opdBrightOnEnvironmentExWithForce(&failRun, OPD_ENERGY_MODE_HIGH, 1, 0, true, 0.88f, 1000ULL, &apply, &forceHw));
    assert(opdBrightOnEnvironmentExWithForce(&failRun, OPD_ENERGY_MODE_AUTO, 0, 1, true, 0.50f, 2000ULL, &apply, &forceHw));
    uint64_t retryDelay = 0ULL;
    assert(opdBrightNoteApplyFailed(&failRun, 2000ULL, &retryDelay) && failRun.unappliedRestore);

    OpdBrightState failRespawn{};
    opdBrightInitBootEx(&failRespawn, failRun.saved,
                        failRun.lastPersistedMode, failRun.lastPersistedAC, failRun.lastPersistedReduce,
                        /*isNewBoot=*/false, /*lastDeferred=*/failRun.unappliedRestore);
    assert(opdBrightOnEnvironmentExWithForce(&failRespawn, OPD_ENERGY_MODE_AUTO, 0, 1, true, 0.50f, 2500ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.80f) && nearEq(failRespawn.saved[OPD_ENERGY_MODE_AUTO], 0.80f));
    opdBrightNoteApplySucceeded(&failRespawn);
    assert(!failRespawn.unappliedRestore);
}

static void test45sColdBootDeferralAndNewBootVsKeepAliveRespawnSymmetry() {
    const float persisted[3] = {0.85f, 0.40f, 0.90f};
    float apply = -1.0f;
    bool forceHw = false;

    // 1. Same-(mode=0, ac=0, reduce=1) COLD REBOOT (`isNewBootSession = true`) starting at t = 15 s
    //    while `Opd2515Backlight` is still in its 45 s deferral (`displayActive = false`):
    //    [D4-1] Before initial `startup` sync runs (`activeMode == -1`), an early `opdBrightOnDisplayInactive`
    //    callback MUST NOT allow `savePrefsIfDirty()` to flush `last_boot_uuid` or `deferred_apply_pending = 0`!
    OpdBrightState coldBoot{};
    opdBrightInitBoot(&coldBoot, persisted, OPD_ENERGY_MODE_AUTO, /*lastAC=*/0, /*lastReduce=*/1, /*isNewBoot=*/true);
    assert(!opdBrightCanPersistSessionState(&coldBoot));
    opdBrightOnDisplayInactive(&coldBoot, 14900ULL);
    assert(!opdBrightCanPersistSessionState(&coldBoot) && coldBoot.isNewBootSession);
    assert(!opdBrightOnEnvironmentExWithForce(&coldBoot, OPD_ENERGY_MODE_AUTO, 0, 1, /*displayActive=*/false, -1.0f, 15000ULL, &apply, &forceHw));
    assert(opdBrightCanPersistSessionState(&coldBoot) && coldBoot.deferredApplyPending && coldBoot.unappliedRestore && coldBoot.applyFailures == 0u);
    assert(opdBrightOnEnvironmentExWithForce(&coldBoot, OPD_ENERGY_MODE_AUTO, 0, 1, /*displayActive=*/true, 0.50f, 45000ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.85f) && nearEq(coldBoot.saved[OPD_ENERGY_MODE_AUTO], 0.85f));
    opdBrightNoteApplySucceeded(&coldBoot);
    assert(!coldBoot.unappliedRestore);

    // 1b. [OPEN-3] Same-(mode=0, ac=0, reduce=1) COLD REBOOT (`isNewBootSession = true`) where user logs
    //     in AFTER 45 s (`displayActive = true`) and CoreBrightness software `liveBrightness` ALREADY equals
    //     `saved[0] = 0.85f` while hardware was stuck at 55% boot default: MUST still return `true` with
    //     `forceHw == true` to synchronize the physical OLED panel!
    OpdBrightState lateColdBoot{};
    opdBrightInitBoot(&lateColdBoot, persisted, OPD_ENERGY_MODE_AUTO, /*lastAC=*/0, /*lastReduce=*/1, /*isNewBoot=*/true);
    assert(opdBrightOnEnvironmentExWithForce(&lateColdBoot, OPD_ENERGY_MODE_AUTO, 0, 1, /*displayActive=*/true, 0.85f, 60000ULL, &apply, &forceHw));
    assert(forceHw && nearEq(apply, 0.85f) && lateColdBoot.unappliedRestore);
    opdBrightNoteApplySucceeded(&lateColdBoot);
    assert(!lateColdBoot.unappliedRestore);

    // 2. Direction B (Battery -> AC login/boot):
    const float battPersisted[3] = {0.45f, 0.35f, 0.90f};
    OpdBrightState battToAc{};
    opdBrightInitBoot(&battToAc, battPersisted, OPD_ENERGY_MODE_AUTO, /*lastAC=*/0, /*lastReduce=*/1, /*isNewBoot=*/false);
    assert(opdBrightOnEnvironmentEx(&battToAc, OPD_ENERGY_MODE_AUTO, /*ac=*/1, /*reduce=*/0, true, 0.6225f, 1000ULL, &apply));
    assert(nearEq(apply, 0.45f) && nearEq(battToAc.saved[OPD_ENERGY_MODE_AUTO], 0.45f));

    // 3. Contrast: clean mid-session KeepAlive respawn (`isNewBootSession = false, lastDeferred = false`)
    //    in SAME (mode=0, ac=0, reduce=1) adopts live user brightness `0.72f`:
    OpdBrightState respawnSt{};
    opdBrightInitBoot(&respawnSt, persisted, OPD_ENERGY_MODE_AUTO, /*lastAC=*/0, /*lastReduce=*/1, /*isNewBoot=*/false);
    assert(!opdBrightOnEnvironmentEx(&respawnSt, OPD_ENERGY_MODE_AUTO, 0, 1, true, 0.72f, 2000ULL, &apply));
    assert(nearEq(respawnSt.saved[OPD_ENERGY_MODE_AUTO], 0.72f) && !respawnSt.unappliedRestore);
}

static void testResolveEnvironmentCurrentSettingsReduceAuthorityAndBoundaries() {
    int mode = -1, ac = -1, reduce = -1;
    opdBrightResolveEnvironment(0, true, 2, true, 1, true, true, 2, false, 0, 2, &mode, &ac, &reduce);
    assert(mode == OPD_ENERGY_MODE_HIGH && ac == 0 && reduce == 0);
    opdBrightResolveEnvironment(0, true, 2, true, 1, true, true, 2, true, 1, 2, &mode, &ac, &reduce);
    assert(mode == OPD_ENERGY_MODE_HIGH && ac == 0 && reduce == 1);
    opdBrightResolveEnvironment(0, false, 0, true, 1, false, false, 0, false, 0, 1, &mode, &ac, &reduce);
    assert(mode == OPD_ENERGY_MODE_LOW && ac == 0 && reduce == 1);

    assert(!opdBrightValid(NAN) && !opdBrightValid(INFINITY) && !opdBrightValid(-0.01f) && !opdBrightValid(1.01f));
    assert(nearEq(opdBrightClamp(NAN), 0.5f) && nearEq(opdBrightClamp(-2.0f), 0.0f) && nearEq(opdBrightClamp(5.0f), 1.0f));
    assert(opdBrightClampMode(-1) == OPD_ENERGY_MODE_AUTO && opdBrightClampMode(3) == OPD_ENERGY_MODE_AUTO);
    assert(nearEq(opdBrightDefaultForUnsetMode(OPD_ENERGY_MODE_HIGH, 0.04f, OPD_ENERGY_MODE_LOW), 0.04f));
    assert(nearEq(opdBrightSmoothStep(0.88f, 0.52f, 0ULL, OPD_BRIGHT_SMOOTH_TRANSITION_MS), 0.88f));
    assert(nearEq(opdBrightSmoothStep(0.88f, 0.52f, OPD_BRIGHT_SMOOTH_TRANSITION_MS / 2ULL, OPD_BRIGHT_SMOOTH_TRANSITION_MS), 0.70f));
    assert(nearEq(opdBrightSmoothStep(0.88f, 0.52f, OPD_BRIGHT_SMOOTH_TRANSITION_MS, OPD_BRIGHT_SMOOTH_TRANSITION_MS), 0.52f));
}

} // namespace

int main() {
    testDifferentEnergyModesAcrossUnplugReplug();
    testSettledEditPreservedAcrossTimerLeewayBeforeEarlyRampTick();
    testGuardExpiryInvarianceScreenOffForceWakeAnd60HzBackoffGate();
    testDisplayReconfigFpsSwitchGuardAndPost800msForceResync();
    testCoincidentWakeWithPlugOrModeChangeAndMultiDisplayPanelSelection();
    testDeferredPendingSurvivesSameBootDaemonRespawnAndFailedApply();
    test45sColdBootDeferralAndNewBootVsKeepAliveRespawnSymmetry();
    testResolveEnvironmentCurrentSettingsReduceAuthorityAndBoundaries();
    std::printf("PASS: brightd_host_test (all per-energy-mode invariance, FPS-reconfig resync, deferred-respawn, and 60Hz backoff tests green)\n");
    return 0;
}
