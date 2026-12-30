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
// ~200 nit SDR reset right after setDigitalOutMode() without moving the UI slider.
constexpr uint64_t kFpsSwitchGuardNs = 800000000ULL;
// CoreBrightness raises panel light while WindowServer attenuates SDR pixels.
constexpr uint32_t kHeadroom = 2u << 16;
constexpr uint32_t clampPct(int pct) {
    return pct < 5 ? kMinPct : pct > 100 ? 100u : static_cast<uint32_t>(pct);
}
constexpr uint32_t pctFromSlider(uint32_t value) {
    return value >= kSliderMax ? 100u : clampPct((value * 100u + kSliderMax / 2) / kSliderMax);
}
constexpr uint32_t dbv(int pct) { return clampPct(pct) * kMaxDbv / 100u; }
constexpr uint32_t slider(int pct) { return (clampPct(pct) * kSliderMax + 50u) / 100u; }
// Same XN254 relative light model as oledLeakMilliLuxDbv. Q16 nominal nits
// at each 5..100% drive step: round(600 * 65536 * (dbv(p)/3515)^2.2).
// Interpolate in raw DCS units, not whole percentages, during EDR ramps.
constexpr uint32_t kLight[] = {
    53491, 79887, 113150, 151618, 196294, 247327, 304851, 368991,
    439864, 519899, 604754, 696651, 795681, 901930, 1015482, 1139980,
    1268585, 1404722, 1548462, 1699872, 1859017, 2025961, 2205876, 2388827,
    2579756, 2778720, 2985773, 3200968, 3424357, 3662730, 3902894, 4151400,
    4408297, 4673629, 4947442, 5237972, 5529123, 5828884, 6137299, 6454407,
    6780248, 7114861, 7468228, 7820754, 8182168, 8552505, 8931802, 9320093,
    9717415, 10135545, 10551289, 10976166, 11410208, 11853447, 12305915, 12780973,
    13252261, 13732872, 14222836, 14722185, 15230946, 15749149, 16292040, 16829485,
    17376459, 17932989, 18499103, 19074827, 19660188, 20272356, 20877349, 21492058,
    22116510, 22750730, 23394743, 24067399, 24731353, 25405176, 26088890, 26782520,
    27486089, 28199621, 28943958, 29677771, 30421617, 31175518, 31939497, 32713575,
    33497775, 34314964, 35119763, 35934750, 36759946, 37595371, 38441046, 39321600,
};
constexpr uint32_t fixedNits(int pct) { return kLight[clampPct(pct) - kMinPct]; }
constexpr uint32_t pctFromDbv(uint32_t level) {
    return level >= kMaxDbv ? 100u : clampPct((level * 100u + kMaxDbv / 2u) / kMaxDbv);
}
constexpr uint32_t dbvFromFixedNits(int32_t fixed) {
    if (fixed <= int32_t(fixedNits(kMinPct))) return dbv(kMinPct);
    const uint32_t n = static_cast<uint32_t>(fixed);
    if (n >= fixedNits(100)) return kMaxDbv;
    uint32_t lo = kMinPct, hi = 100;
    while (hi - lo > 1) {
        const uint32_t mid = (lo + hi) / 2;
        if (fixedNits(mid) <= n) lo = mid;
        else hi = mid;
    }
    const uint32_t span = fixedNits(hi) - fixedNits(lo);
    return dbv(lo) + ((n - fixedNits(lo)) * (dbv(hi) - dbv(lo)) + span / 2) / span;
}
constexpr uint32_t milliNitsFromDbv(uint32_t level) {
    if (level >= kMaxDbv) return kMaxNits * 1000u;
    if (level < dbv(kMinPct)) level = dbv(kMinPct);
    const uint32_t lo = ((level + 1) * 100 - 1) / kMaxDbv;
    const uint32_t n = fixedNits(lo) + (level - dbv(lo)) * (fixedNits(lo + 1) - fixedNits(lo)) /
        (dbv(lo + 1) - dbv(lo));
    return (uint64_t(n) * 1000 + 32768) >> 16;
}
constexpr bool inFpsSwitchGuard(uint64_t nowAbs, uint64_t guardUntilAbs) {
    return guardUntilAbs != 0ULL && nowAbs < guardUntilAbs;
}
constexpr bool shouldIgnoreFpsReconfig(bool inGuard, uint32_t requestedDbv, uint32_t targetDbv) {
    return inGuard && requestedDbv != targetDbv;
}
}
