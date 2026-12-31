// SPDX-License-Identifier: BSD-2-Clause-Patent
// How long the CPU cores and the GPU ran at which clock and how long they were idle, and the names under which the tools
// of macOS look for it (Opd2515PowerReport.cpp). No kernel in here: tests/power_report_host_test.cpp compiles the same code.
//
// Where the names and forms come from, all of it public:
//   element, state id, units, list of channels    XNU: iokit/IOKit/IOReportTypes.h, IOKernelReportStructs.h, IOKernelReporters.h
//   "CPU Stats" and "GPU Stats" with their three subgroups, ECPU and PCPU for a cluster, the first state IDLE or OFF,
//   voltage-states9 in Hz                         SocPowerBuddy (github.com/dehydratedpotato/socpowerbud): socpwrbud/socpwrbud.m
//   "Energy Model", GPUPH, ECPU or PCPU and a number for a core, one state for each clock of the table, [0] of
//   voltage-states9 is OFF                        macmon (github.com/vladkens/macmon): src/metrics.rs, src/sources.rs
//   voltage-states1 and voltage-states5 of the node pmgr: 65536e9 / Hz, then mV
//                                                 HopOS (pkg.go.dev/github.com/xinix00/HopOS/metal/board/apple)
//   cluster-id of a CPU's node                    m1n1 (github.com/AsahiLinux/m1n1): proxyclient/m1n1/hv/__init__.py
// Ours: which core has which number, the names of the states (1225MHz), and the channel NOMETER.
#pragma once
#include <stdint.h>

namespace opd2515_power_report {

constexpr uint32_t kCpus = 8u, kClusters = 2u, kFirstPrime = 6u;   // cpu0-5 middle cores, cpu6-7 prime cores
constexpr uint32_t kMaxSteps = 32u;                                // clocks of one cluster (kScmiMaxLevels)
constexpr uint32_t kMaxGpu = 32u;                                  // clocks of the GPU, [0] is off or idle (kGxMax)

constexpr uint32_t clusterOf(uint32_t cpu) { return cpu < kFirstPrime ? 0u : 1u; }

// ---- Time given to parts: they always add up to the time that has passed (mach_absolute_time) ----

// A counter that only grows, and how much of it has been given away. Another core writes it, so it may be a little ahead of
// the clock it is compared with: what does not fit is given away the next time, nothing is counted twice or lost.
struct Source {
    uint64_t seen;
    uint64_t take(uint64_t now, uint64_t room) {
        uint64_t d = now > seen ? now - seen : 0u;
        if (d > room) d = room;
        seen += d;
        return d;
    }
};

// Between two calls of close() the clock is the one that was asked for last. That the hardware held it lower is not seen.
struct CpuTime {
    uint64_t upTo;
    Source   idle[kCpus];
    uint32_t steps[kClusters], step[kClusters];      // how many clocks; the present one, 1.., 0 = not known: such time is in no state
    uint64_t core[kCpus][kMaxSteps + 1u];            // [0] idle, [1..] at this clock
    uint64_t cluster[kClusters][kMaxSteps + 1u];     // the same for the busiest core of each interval: at least one core worked so long

    void start(uint64_t now, const uint64_t idleNow[kCpus]) {
        upTo = now;
        for (uint32_t i = 0u; i < kCpus; ++i) idle[i].seen = idleNow[i];
    }
    void close(uint64_t now, const uint64_t idleNow[kCpus]) {
        if (now <= upTo) return;
        const uint64_t span = now - upTo;
        upTo = now;
        uint64_t most[kClusters] = {};
        for (uint32_t i = 0u; i < kCpus; ++i) {
            const uint32_t c = clusterOf(i);
            const uint64_t rest = idle[i].take(idleNow[i], span), busy = span - rest;
            if (step[c] == 0u) continue;
            core[i][0] += rest;
            core[i][step[c]] += busy;
            if (busy > most[c]) most[c] = busy;
        }
        for (uint32_t c = 0u; c < kClusters; ++c) {
            if (step[c] == 0u) continue;
            cluster[c][step[c]] += most[c];
            cluster[c][0] += span - most[c];
        }
    }
    // From now on; close() comes first.
    void set(uint32_t c, uint32_t index) {
        if (c < kClusters) step[c] = index < steps[c] ? index + 1u : 0u;
    }
};

// The GPU's driver looks at a counter of busy time every 16 ms, and less often or not at all while there is nothing to do.
struct GpuTime {
    uint64_t upTo;
    uint32_t steps;                                  // with [0]
    uint64_t state[kMaxGpu];                         // [0] off or idle

    void start(uint64_t now) { upTo = now; }
    // At `now` the driver has seen `busy` of the last `span` at the clock `step`. Time that belongs to no such look is in no state.
    void look(uint64_t now, uint64_t span, uint64_t busy, uint32_t step) {
        if (now <= upTo) return;
        uint64_t room = now - upTo;
        upTo = now;
        if (room > span) room = span;
        if (step == 0u || step >= steps) return;
        if (busy > room) busy = room;
        state[step] += busy;
        state[0] += room - busy;
    }
    // It has rested up to now: the driver has not looked for `longest` because there is nothing to do, or the GPU is off (0).
    void resting(uint64_t now, uint64_t longest) {
        if (now <= upTo || now - upTo < longest) return;
        state[0] += now - upTo;
        upTo = now;
    }
};

// ---- Names and forms ----

constexpr uint32_t mhzOf(uint32_t khz) { return (khz + 500u) / 1000u; }

// The first value of a pair in voltage-states1 and voltage-states5: 65536e9 / Hz. voltage-states9 has Hz.
constexpr uint32_t periodOf(uint32_t khz) {
    return khz == 0u ? 0u : static_cast<uint32_t>((65536000000ull + khz / 2u) / khz);
}

// Up to eight letters as a number, the last one lowest: IOREPORT_MAKEID with the zeros in front. Programs read it as the name.
constexpr uint64_t idOf(const char *s) {
    uint64_t v = 0u;
    for (uint32_t i = 0u; i < 8u && s[i] != '\0'; ++i) v = v << 8 | static_cast<uint8_t>(s[i]);
    return v;
}
constexpr uint64_t idOfMhz(uint32_t mhz) {           // "1225MHz"
    char t[9] = {};
    uint32_t n = 0u;
    for (uint32_t d = 10000u; d != 0u; d /= 10u) if (mhz >= d || d == 1u) t[n++] = static_cast<char>('0' + mhz / d % 10u);
    t[n++] = 'M'; t[n++] = 'H'; t[n] = 'z';
    return idOf(t);
}

enum Kind : uint8_t { kClusterSteps, kCoreSteps, kGpuSteps, kNoEnergy };
struct Channel { const char *name; Kind kind; uint8_t which; };
constexpr Channel kChannels[] = {
    {"ECPU", kClusterSteps, 0u}, {"PCPU", kClusterSteps, 1u},
    {"ECPU0", kCoreSteps, 0u},   {"ECPU1", kCoreSteps, 1u},  {"ECPU2", kCoreSteps, 2u}, {"ECPU3", kCoreSteps, 3u},
    {"ECPU4", kCoreSteps, 4u},   {"ECPU5", kCoreSteps, 5u},  {"PCPU0", kCoreSteps, 6u}, {"PCPU1", kCoreSteps, 7u},
    {"GPUPH", kGpuSteps, 0u},
    {"NOMETER", kNoEnergy, 0u},
};

struct Group { Kind kind; const char *name, *sub; };
constexpr Group kGroups[] = {
    {kClusterSteps, "CPU Stats", "CPU Complex Performance States"},
    {kCoreSteps, "CPU Stats", "CPU Core Performance States"},
    {kGpuSteps, "GPU Stats", "GPU Performance States"},
    // Nothing in the tablet measures the energy of the cores or of the GPU. powermetrics of macOS 27.3 once ended with "Abort trap"
    // while this group was missing, so there is one channel, of our own name, that is always 0.
    {kNoEnergy, "Energy Model", "Not measured, always 0"},
};

constexpr const Channel *channelOf(uint64_t id) {
    for (const Channel &c : kChannels) if (idOf(c.name) == id) return &c;
    return nullptr;
}

// Everything that is counted, and what it needs to be named.
struct Accounts {
    CpuTime cpu;
    GpuTime gpu;
    uint32_t khz[kClusters][kMaxSteps];
    uint32_t gpuMhz[kMaxGpu];
};

// How many states a channel has, 0 = it does not exist here.
inline uint32_t elementsOf(const Accounts &a, const Channel &c) {
    const uint32_t cluster = c.kind == kCoreSteps ? clusterOf(c.which) : c.which;
    switch (c.kind) {
    case kClusterSteps:
    case kCoreSteps: return a.cpu.steps[cluster] != 0u ? a.cpu.steps[cluster] + 1u : 0u;
    case kGpuSteps:  return a.gpu.steps;                // 1 = its driver is not up: off all the time
    case kNoEnergy:  return 1u;
    }
    return 0u;
}

// The four values of element `i`. A state (IOStateReportValues): its name, how often it was entered (not counted: 0), the time in
// it, 0. A number (IOSimpleReportValues): itself, 0, 0, 0.
inline void values(const Accounts &a, const Channel &c, uint32_t i, uint64_t (&v)[4]) {
    v[0] = v[1] = v[2] = v[3] = 0u;
    switch (c.kind) {
    case kClusterSteps:
        v[0] = i == 0u ? idOf("IDLE") : idOfMhz(mhzOf(a.khz[c.which][i - 1u]));
        v[2] = a.cpu.cluster[c.which][i];
        break;
    case kCoreSteps:
        v[0] = i == 0u ? idOf("IDLE") : idOfMhz(mhzOf(a.khz[clusterOf(c.which)][i - 1u]));
        v[2] = a.cpu.core[c.which][i];
        break;
    case kGpuSteps:
        v[0] = i == 0u ? idOf("OFF") : idOfMhz(a.gpuMhz[i]);
        v[2] = a.gpu.state[i];
        break;
    case kNoEnergy:
        break;
    }
}

}  // namespace opd2515_power_report
