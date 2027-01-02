// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace opd2515_bl {
// Nominal SDR mapping for XN254. Keep HBM and panel blanking separate.
// Percentages refer to DCS drive, not calibrated photometer measurements.
constexpr uint32_t kMaxNits = 600;
constexpr uint32_t kMinPct = 5;
constexpr uint32_t kSliderMax = 65536;
constexpr uint32_t kMaxDbv = 3515;
// Post-refresh-rate-switch guard window (800 ms): macOS corebrightnessd emits a transient
// ~33% (200 nits) SDR reset right after setDigitalOutMode() without moving the UI slider.
constexpr uint64_t kFpsSwitchGuardNs = 800000000ULL;
// How much brighter than white macOS may make HDR content, 16.16. For it macOS raises the whole panel in steps and draws white darker by the same
// factor. That only cancels out where the nits are real; here they stand for a share of the drive level, and white gets up to 2.3 times as bright.
constexpr uint32_t kHeadroom = 1u << 16;
constexpr uint32_t clampPct(int pct) {
    return pct < 5 ? kMinPct : pct > 100 ? 100u : static_cast<uint32_t>(pct);
}
constexpr uint32_t pctFromFixedNits(int32_t fixed) {
    return fixed <= 0 ? kMinPct : clampPct(static_cast<int>(
        (static_cast<uint64_t>(fixed) * 100u + (kMaxNits << 15)) / (kMaxNits << 16)));
}
constexpr uint32_t pctFromSlider(uint32_t value) {
    return value >= kSliderMax ? 100u : clampPct((value * 100u + kSliderMax / 2) / kSliderMax);
}
constexpr uint32_t dbv(int pct) { return clampPct(pct) * kMaxDbv / 100u; }
constexpr uint32_t slider(int pct) { return (clampPct(pct) * kSliderMax + 50u) / 100u; }
constexpr uint32_t milliNits(int pct) { return clampPct(pct) * kMaxNits * 10u; }
constexpr bool inFpsSwitchGuard(uint64_t nowAbs, uint64_t guardUntilAbs) {
    return guardUntilAbs != 0ULL && nowAbs < guardUntilAbs;
}
constexpr bool shouldIgnoreFpsReconfig(bool inGuard, uint32_t requestedPct, int currentPct) {
    return inGuard && requestedPct != clampPct(currentPct);
}

// The only timed work is bounded scanout discovery and the startup guard.
template <typename Scanout, typename Sleep>
bool waitForScanout(Scanout scanout, Sleep sleep) {
    for (unsigned i = 0; i < 240 && !scanout(); ++i) sleep(500);
    if (!scanout()) return false;
    sleep(45000);
    return true;
}

enum class Event { StartupReady, Wake, Cancel };

// The phase-4 display owner keeps the framebuffer alive for the entire boot.
// Zero initialization is sufficient even before the backlight classes load.
template <typename Framebuffer>
struct Registration {
    template <typename RegisterCommand, typename Start>
    void attach(Framebuffer *fb, RegisterCommand registerCommand, Start start) {
        if (!fb) return;
        Framebuffer *empty = nullptr;
        if (__atomic_compare_exchange_n(&owner, &empty, fb, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            registerCommand();
        tryStart(start);
    }

    template <typename Start, typename ScreenOff, typename Publish>
    void wake(Start start, ScreenOff screenOff, Publish publish) {
        tryStart(start);
        handle(Event::Wake, screenOff, publish);
    }

    template <typename ScreenOff, typename Publish>
    void handle(Event event, ScreenOff screenOff, Publish publish) {
        if (event == Event::Cancel) {
            __atomic_store_n(&phase, Done, __ATOMIC_RELEASE);
            return;
        }
        if (event == Event::StartupReady && !change(Waiting, Armed)) return;
        // Order a wake against arming. If the wake comes first, the worker
        // acquires the screen update before it samples screenOff().
        const unsigned current = __atomic_fetch_or(&phase, 0u, __ATOMIC_ACQ_REL);
        if (current == Idle || current == Done) return;
        Framebuffer *fb = __atomic_load_n(&owner, __ATOMIC_ACQUIRE);
        const bool awake = current == Armed && !screenOff();
        if (fb->isInactive()) {
            __atomic_store_n(&phase, Done, __ATOMIC_RELEASE);
            return;
        }
        // Cancellation and publication compete for the same commitment point.
        // The callback can synchronously re-enter and will already see Done.
        if (awake && change(Armed, Done)) publish(fb);
    }

private:
    enum { Idle, Waiting, Armed, Done };
    Framebuffer *owner;
    unsigned phase;

    bool change(unsigned from, unsigned to) {
        return __atomic_compare_exchange_n(&phase, &from, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    template <typename Start>
    void tryStart(Start start) {
        if (!__atomic_load_n(&owner, __ATOMIC_ACQUIRE) || !change(Idle, Waiting)) return;
        // A failed start creates no worker. Retry only on another attach or wake.
        if (!start()) change(Waiting, Idle);
    }
};
}
