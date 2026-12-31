// SPDX-License-Identifier: BSD-2-Clause-Patent
// How hot macOS believes the tablet to be (s6 tune thermal.macos). Programs read it as ProcessInfo.thermalState and do less while it is high.
// No kernel dependency: tests/thermal_level_host_test.cpp
//
// Who does what on a Mac: the SMC has the key 'mTPL', the kernel's AppleSMCSensorDispatcher hands it to thermalmonitord, and that one posts
// com.apple.system.thermalpressurelevel, from which ProcessInfo.thermalState is made. Where this is known from:
//  - the notification and the names of the levels: Apple's public header libkern/OSThermalNotification.h;
//  - the key, its values 0 to 3, the four calls and their sizes: the ports of zhangxucheng018 (UniXNU-iceland, package/power/IcelandThermalLevel.cpp)
//    and juniorWee (y700-gen5-macos, BaldurThermalLevel.cpp), both BSD-2-Clause-Patent.
#ifndef OPD2515_THERMAL_LEVEL_H
#define OPD2515_THERMAL_LEVEL_H

#include <stdint.h>

extern "C" uint64_t mach_continuous_time(void);
extern "C" void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);

namespace opd2515_thermal_level {

// kOSThermalPressureLevel... of the public header for macOS. The next one there, 4 (sleeping), means that the Mac is about to sleep because of the
// heat: never ours.
enum Level : uint8_t { kNominal = 0u, kModerate = 1u, kHeavy = 2u, kTrapping = 3u };

// Our own policy has the same four levels (Opd2515ThermalPower.cpp, gGov.pressure). It may change them ten times a second; a program that reacts
// wants to hear of what lasts. One step at a time, up after three seconds, down after fifteen.
constexpr uint32_t kUpMs = 3000u, kDownMs = 15000u;
constexpr uint32_t kDeafMs = 10000u;              // so long without a word from the policy: nobody knows, that is nominal

struct Slow {
    uint8_t  level;
    int8_t   way;                                 // +1 hotter than told, -1 cooler, 0 as told
    uint64_t sinceMs, heardMs;

    void hear(uint32_t policy, uint64_t now) {
        const uint8_t want = policy > kTrapping ? static_cast<uint8_t>(kTrapping) : static_cast<uint8_t>(policy);
        if (heardMs == 0u || now - heardMs >= kDeafMs) *this = {};
        heardMs = now;
        const int8_t to = want > level ? 1 : want < level ? -1 : 0;
        if (to != way) {
            way = to;
            sinceMs = now;
        }
        if (to == 0 || now - sinceMs < (to > 0 ? kUpMs : kDownMs)) return;
        level = static_cast<uint8_t>(level + to);
        sinceMs = now;
    }
};
// What a reader gets, on another thread: the last level and when the policy spoke last.
static inline uint32_t told(uint8_t level, uint64_t heardMs, uint64_t now) { return heardMs == 0u || now - heardMs >= kDeafMs ? 0u : level; }

// A test of what macOS does at a level, without heating the tablet: for a limited time macOS is told this level. Nothing else hears of it.
constexpr uint32_t kForceMostS = 120u;
struct Force { uint32_t level, seconds; };        // seconds 0: the test ends now
static inline bool forceParse(const char *p, Force &out) {   // "<0..3> <0..120>", nothing else
    if (!p || p[0] < '0' || p[0] > '3' || p[1] != ' ' || p[2] == '\0') return false;
    uint32_t s = 0u;
    for (const char *q = p + 2; *q != '\0'; ++q) {
        if (*q < '0' || *q > '9') return false;
        s = s * 10u + static_cast<uint32_t>(*q - '0');
        if (s > kForceMostS) return false;
    }
    out = { static_cast<uint32_t>(p[0] - '0'), s };
    return true;
}

// The clock that goes on while the tablet sleeps: a level from before a sleep is old after it, and a test ends in time.
static inline uint64_t clockMs() {
    uint64_t ns = 0u;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / 1000000u;
}

// The policy's thread writes, thermalmonitord's reads, the console forces.
struct Mac {
    Slow slow;                                    // only the policy's thread
    volatile uint8_t  level;
    volatile uint64_t atMs, forced;               // forced: until when in ms, times four, plus the level; 0 = no test

    void hear(uint32_t policy) {
        const uint64_t now = clockMs();
        slow.hear(policy, now);
        __atomic_store_n(&level, slow.level, __ATOMIC_RELEASE);
        __atomic_store_n(&atMs, now, __ATOMIC_RELEASE);
    }
    void force(const Force &f) { __atomic_store_n(&forced, f.seconds == 0u ? 0u : (clockMs() + 1000u * f.seconds) << 2 | (f.level & 3u), __ATOMIC_RELEASE); }
    uint32_t testMs() const {                     // what is left of a test
        const uint64_t until = __atomic_load_n(&forced, __ATOMIC_ACQUIRE) >> 2, now = clockMs();
        return until > now ? static_cast<uint32_t>(until - now) : 0u;
    }
    uint32_t now() const {
        const uint64_t f = __atomic_load_n(&forced, __ATOMIC_ACQUIRE), at = __atomic_load_n(&atMs, __ATOMIC_ACQUIRE), t = clockMs();
        return (f >> 2) > t ? static_cast<uint32_t>(f & 3u) : told(__atomic_load_n(&level, __ATOMIC_ACQUIRE), at, t);
    }
};

// ---- The calls of thermalmonitord ----
constexpr uint32_t kKey = 0x6d54504cu;            // 'mTPL'
constexpr uint32_t kSlots = 15u;                  // a list has room for so many keys, ours has one
constexpr uint32_t kListBytes = 4u * kSlots;      // 60
constexpr uint32_t kWriteBytes = 88u;             // a count and up to five keys with values, which it wants to have written into the SMC
constexpr uint32_t kWritesMost = 5u;
enum Selector : uint32_t { kCount = 0u, kKeys = 1u, kValues = 2u, kWrite = 3u, kSelectors = 4u };

static inline void list(uint32_t out[kSlots], uint32_t first) {
    out[0] = first;
    for (uint32_t i = 1u; i < kSlots; ++i) out[i] = 0u;
}
static inline bool writeOk(const uint8_t *in, uint32_t bytes) { return in && bytes == kWriteBytes && in[0] <= kWritesMost; }

}  // namespace opd2515_thermal_level

#endif  // OPD2515_THERMAL_LEVEL_H
