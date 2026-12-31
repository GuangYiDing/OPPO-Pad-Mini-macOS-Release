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

// The display owner lends its boot-lifetime reference and cancels before
// stop/detach. Keep the same lock from the final check through publication.
template <typename Framebuffer>
struct Registration {
    Framebuffer *pending;
    bool armed;

    template <typename Lock, typename ScreenOff, typename Publish>
    void handle(Lock *lock, Event event, ScreenOff screenOff, Publish publish) {
        IOLockLock(lock);
        if (Framebuffer *fb = take(event, screenOff)) publish(fb);
        IOLockUnlock(lock);
    }

private:
    template <typename ScreenOff>
    Framebuffer *take(Event event, ScreenOff screenOff) {
        if (!pending) return nullptr;
        if (event == Event::StartupReady) armed = true;
        // Sample after arming so a wake on either side of the guard is seen.
        const bool awake = event != Event::Cancel && armed && !screenOff();
        if (event == Event::Cancel || pending->isInactive()) {
            pending = nullptr;
            return nullptr;
        }
        if (!awake) return nullptr;
        Framebuffer *fb = pending;
        pending = nullptr;
        return fb;
    }
};
}
