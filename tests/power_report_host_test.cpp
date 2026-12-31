// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for Opd2515PowerReport.h. Where the expected values come from: the clocks are made up (not the tables of the
// tablet), the form of a state's name from IOREPORT_MAKEID in XNU's IOReportTypes.h, 65536e9 / Hz from HopOS, the names of the groups and
// what a reader does with the states from programs that read them on a Mac (SocPowerBuddy, macmon). The work of the cores is
// made up here, so its share of time and its mean clock are known without the code under test.
#include "../board/opd2515/package/Opd2515PowerReport.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>
#ifdef NDEBUG
#error "the asserts are the test"
#endif
using namespace opd2515_power_report;

static constexpr uint64_t kMs = 24000u;                    // 24 MHz
static uint64_t sum(const uint64_t *p, uint32_t n) { uint64_t s = 0u; while (n-- > 0u) s += p[n]; return s; }

static const uint32_t kPerf[] = {384000, 556800, 748800, 960000, 1152000, 1363200, 1996800, 3321600};
static const uint32_t kPrime[] = {384000, 614400, 1017600, 2246400, 3801600};
static const uint32_t kGpu[] = {0, 160, 342, 1225};

static std::unique_ptr<Accounts> fresh() {
    auto a = std::make_unique<Accounts>();                 // zeroed
    a->cpu.steps[0] = sizeof(kPerf) / sizeof(kPerf[0]);
    a->cpu.steps[1] = sizeof(kPrime) / sizeof(kPrime[0]);
    memcpy(a->khz[0], kPerf, sizeof(kPerf));
    memcpy(a->khz[1], kPrime, sizeof(kPrime));
    a->gpu.steps = sizeof(kGpu) / sizeof(kGpu[0]);
    memcpy(a->gpuMhz, kGpu, sizeof(kGpu));
    return a;
}

// A tablet in which the idle time of each core is known exactly.
struct Cores {
    uint64_t now = 1000000u, idle[kCpus] = {};
    void run(uint64_t span, std::initializer_list<uint32_t> busyPercent) {
        now += span;
        uint32_t i = 0u;
        for (uint32_t b : busyPercent) idle[i++] += span - span * b / 100u;
        while (i < kCpus) idle[i++] += span;
    }
};

static void testClocks() {
    auto a = fresh();
    CpuTime &c = a->cpu;
    Cores t;
    for (uint32_t i = 0u; i < kCpus; ++i) t.idle[i] = 777u * i;   // counters that have run since the start of the kernel
    c.start(t.now, t.idle);
    const uint64_t began = t.now;
    c.set(0u, 2u);
    c.set(1u, 4u);
    t.run(100u * kMs, {50, 0, 0, 0, 0, 0, 100, 0});
    c.close(t.now, t.idle);
    assert(c.core[0][3] == 50u * kMs && c.core[0][0] == 50u * kMs);
    assert(c.core[1][3] == 0u && c.core[1][0] == 100u * kMs);
    assert(c.core[6][5] == 100u * kMs && c.core[6][0] == 0u && c.core[7][0] == 100u * kMs);
    // the clusters do not mix, and each has the time of its busiest core
    assert(c.cluster[0][3] == 50u * kMs && c.cluster[1][5] == 100u * kMs && c.cluster[0][5] == 0u);
    // the clock changes: what was before stays where it is
    c.set(0u, 7u);
    t.run(10u * kMs, {100, 20, 0, 0, 0, 0, 0, 0});
    c.close(t.now, t.idle);
    assert(c.core[0][3] == 50u * kMs && c.core[0][8] == 10u * kMs && c.core[1][8] == 2u * kMs && c.cluster[0][8] == 10u * kMs);
    // a call that comes twice or too late changes nothing
    c.close(t.now, t.idle);
    c.close(t.now - 5u, t.idle);
    assert(c.core[0][8] == 10u * kMs && c.upTo == t.now);
    for (uint32_t i = 0u; i < kCpus; ++i) assert(sum(c.core[i], kMaxSteps + 1u) == t.now - began);
    for (uint32_t i = 0u; i < kClusters; ++i) assert(sum(c.cluster[i], kMaxSteps + 1u) == t.now - began);
    // a clock that is not in the table, and a cluster that there is not: this time is in no state, the other cluster goes on
    const uint64_t rested = c.core[0][0];
    c.set(0u, 99u);
    c.set(7u, 0u);
    t.run(5u * kMs, {40, 100, 100, 100, 100, 100, 100, 100});
    c.close(t.now, t.idle);
    assert(c.core[0][8] == 10u * kMs && sum(c.core[0], kMaxSteps + 1u) == t.now - began - 5u * kMs);
    assert(sum(c.cluster[0], kMaxSteps + 1u) == t.now - began - 5u * kMs);
    assert(sum(c.core[7], kMaxSteps + 1u) == t.now - began && sum(c.cluster[1], kMaxSteps + 1u) == t.now - began);
    // known again: the idle time of before does not come after
    c.set(0u, 0u);
    t.run(20u * kMs, {100, 0, 0, 0, 0, 0, 0, 0});
    c.close(t.now, t.idle);
    assert(c.core[0][1] == 20u * kMs && c.core[0][0] == rested && c.cluster[0][1] == 20u * kMs);
    assert(sum(c.core[0], kMaxSteps + 1u) == t.now - began - 5u * kMs && sum(c.cluster[0], kMaxSteps + 1u) == t.now - began - 5u * kMs);
}

// A table as long as the arrays: its last clock is counted, and the index after it, with which the driver says "not known", is none.
static void testFullTable() {
    auto a = fresh();
    CpuTime &c = a->cpu;
    c.steps[0] = c.steps[1] = kMaxSteps;
    c.set(0u, kMaxSteps - 1u);
    c.set(1u, kMaxSteps);
    assert(c.step[0] == kMaxSteps && c.step[1] == 0u);
    Cores t;
    c.start(t.now, t.idle);
    t.run(kMs, {100, 0, 0, 0, 0, 0, 100, 0});
    c.close(t.now, t.idle);
    assert(c.core[0][kMaxSteps] == kMs && c.cluster[0][kMaxSteps] == kMs && sum(c.core[6], kMaxSteps + 1u) == 0u);
    c.set(0u, kMaxSteps);
    assert(c.step[0] == 0u);
}

// The idle counter belongs to another core: it may be a little ahead of our clock or seem to go back.
static void testCountersThatRunAhead() {
    auto a = fresh();
    CpuTime &c = a->cpu;
    uint64_t idle[kCpus] = {};
    c.start(1000u, idle);
    c.set(0u, 0u);
    c.set(1u, 0u);
    idle[0] = 700u;                                        // 500 have passed, it says 700
    c.close(1500u, idle);
    assert(c.core[0][0] == 500u && c.core[0][1] == 0u);
    idle[0] = 690u;                                        // back
    c.close(1600u, idle);
    assert(c.core[0][0] == 600u && c.core[0][1] == 0u);    // from the 200 that were too much
    idle[0] = 700u;
    c.close(1800u, idle);
    assert(c.core[0][0] == 700u && c.core[0][1] == 100u);
}

static void testGpu() {
    auto a = fresh();
    GpuTime &g = a->gpu;
    g.start(1000u);
    g.look(1000u + 16u * kMs, 16u * kMs, 4u * kMs, 2u);
    assert(g.state[2] == 4u * kMs && g.state[0] == 12u * kMs);
    // the counter runs at 19.2 MHz and is read a little later than the clock: not more than the whole time
    g.look(1000u + 32u * kMs, 16u * kMs, 16u * kMs + 40u, 3u);
    assert(g.state[3] == 16u * kMs && g.state[0] == 12u * kMs);
    // the driver did not look for 84 ms (its own clock control was off): this time is in no state
    g.look(1000u + 132u * kMs, 16u * kMs, 0u, 1u);
    assert(g.state[0] == 28u * kMs);
    // it pauses because the GPU rests: idle, but not before the pause is longer than any while there is work
    g.resting(1000u + 140u * kMs, 250u * kMs);
    assert(g.state[0] == 28u * kMs);
    g.resting(1000u + 1132u * kMs, 250u * kMs);
    assert(g.state[0] == 1028u * kMs);
    // the look after that covers the pause too, it does not count a second time
    g.look(1000u + 1140u * kMs, 1008u * kMs, 8u * kMs, 1u);
    assert(g.state[1] == 8u * kMs && g.state[0] == 1028u * kMs);
    g.look(1000u + 1141u * kMs, kMs, kMs, 4u);             // no such clock
    g.look(1000u + 1142u * kMs, kMs, kMs, 0u);
    assert(sum(g.state, kMaxGpu) == (1140u - 84u) * kMs);
    g.look(1000u + 1150u * kMs, 100u * kMs, 0u, 1u);       // neither does this time come with the next look
    assert(sum(g.state, kMaxGpu) == (1148u - 84u) * kMs);
}

// A deep sleep switches the GPU off, and it stays off after the wake until the first picture. Its driver says so ten times a second,
// a reader comes in between: all of this time is off, for every reader. The clock control begins anew afterwards.
static void testGpuSwitchedOff() {
    auto a = fresh();
    GpuTime &g = a->gpu;
    uint64_t now = 5000u;
    g.start(now);
    g.look(now += 16u * kMs, 16u * kMs, 16u * kMs, 3u);
    uint64_t before = g.state[0];
    for (int k = 0; k < 100; ++k) {
        g.resting(now += 5u * kMs, 0u);                    // a reader
        assert(g.state[0] - before == 5u * kMs);
        g.resting(now += 95u * kMs, 0u);
        assert(g.state[0] - before == 100u * kMs);
        before = g.state[0];
    }
    assert(g.state[0] == 10000u * kMs);
    now += 2u;                                             // until the control looks for the first time: lost
    g.look(now += 16u * kMs, 16u * kMs, 8u * kMs, 2u);
    assert(g.state[2] == 8u * kMs && g.state[0] == 10008u * kMs && sum(g.state, kMaxGpu) == 10032u * kMs);
}

// Random work, clocks and readings: the sums stay right, no value ever goes back.
static void testRandom() {
    srand(2515);
    auto a = fresh(), last = fresh();
    Cores t;
    a->cpu.start(t.now, t.idle);
    a->cpu.set(0u, 0u);
    a->cpu.set(1u, 0u);
    const uint64_t began = t.now;
    for (int k = 0; k < 20000; ++k) {
        const uint64_t span = static_cast<uint64_t>(rand() % 100000);
        t.now += span;
        uint64_t said[kCpus];
        for (uint32_t i = 0u; i < kCpus; ++i) {
            t.idle[i] += static_cast<uint64_t>(rand()) % (span + 1u);
            said[i] = t.idle[i] + static_cast<uint64_t>(rand() % 200);   // read a moment later
        }
        a->cpu.close(t.now, said);
        if (rand() % 3 == 0) a->cpu.set(static_cast<uint32_t>(rand() % 2), static_cast<uint32_t>(rand() % 5));
        for (uint32_t i = 0u; i < kCpus; ++i) {
            assert(sum(a->cpu.core[i], kMaxSteps + 1u) == t.now - began);
            for (uint32_t s = 0u; s <= kMaxSteps; ++s) assert(a->cpu.core[i][s] >= last->cpu.core[i][s]);
        }
        for (uint32_t c = 0u; c < kClusters; ++c) {
            assert(sum(a->cpu.cluster[c], kMaxSteps + 1u) == t.now - began);
            for (uint32_t s = 1u; s <= kMaxSteps; ++s) {
                assert(a->cpu.cluster[c][s] >= last->cpu.cluster[c][s]);
                for (uint32_t i = 0u; i < kCpus; ++i) if (clusterOf(i) == c) assert(a->cpu.cluster[c][s] >= a->cpu.core[i][s]);
            }
        }
        *last = *a;
    }
    for (uint32_t i = 0u; i < kCpus; ++i) assert(std::llabs(static_cast<long long>(t.idle[i] - a->cpu.core[i][0])) < 200);
}

// What a program makes of a state's number: its letters, zeros left out.
static std::string nameOf(uint64_t id) {
    std::string s;
    for (int i = 7; i >= 0; --i) if (const char c = static_cast<char>(id >> (8 * i)); c != 0) s += c;
    return s;
}
static uint64_t makeId(char a, char b, char c, char d, char e, char f, char g, char h) {   // IOREPORT_MAKEID
    uint64_t v = 0u;
    for (char x : {a, b, c, d, e, f, g, h}) v = v << 8 | static_cast<uint8_t>(x);
    return v;
}

// The groups and channels as the readers on a Mac look for them, letter by letter. "Energy Model" has to be there (see Opd2515PowerReport.h).
static void testGroups() {
    static const struct { const char *channel, *group, *sub, *first; } kExpected[] = {
        {"ECPU", "CPU Stats", "CPU Complex Performance States", "IDLE"}, {"PCPU", "CPU Stats", "CPU Complex Performance States", "IDLE"},
        {"ECPU0", "CPU Stats", "CPU Core Performance States", "IDLE"},   {"ECPU1", "CPU Stats", "CPU Core Performance States", "IDLE"},
        {"ECPU2", "CPU Stats", "CPU Core Performance States", "IDLE"},   {"ECPU3", "CPU Stats", "CPU Core Performance States", "IDLE"},
        {"ECPU4", "CPU Stats", "CPU Core Performance States", "IDLE"},   {"ECPU5", "CPU Stats", "CPU Core Performance States", "IDLE"},
        {"PCPU0", "CPU Stats", "CPU Core Performance States", "IDLE"},   {"PCPU1", "CPU Stats", "CPU Core Performance States", "IDLE"},
        {"GPUPH", "GPU Stats", "GPU Performance States", "OFF"},         {"NOMETER", "Energy Model", "Not measured, always 0", ""},
    };
    auto a = fresh();
    size_t n = 0u;
    for (const auto &e : kExpected) {
        const Channel *c = channelOf(idOf(e.channel));
        assert(c != nullptr && strcmp(c->name, e.channel) == 0);
        size_t groups = 0u;
        for (const Group &g : kGroups) {
            if (g.kind != c->kind) continue;
            assert(strcmp(g.name, e.group) == 0 && strcmp(g.sub, e.sub) == 0);
            ++groups;
        }
        assert(groups == 1u);
        uint64_t v[4];
        values(*a, *c, 0u, v);
        assert(nameOf(v[0]) == e.first);
        ++n;
    }
    assert(n == sizeof(kChannels) / sizeof(kChannels[0]) && sizeof(kGroups) / sizeof(kGroups[0]) == 4u);
}

static void testNames() {
    assert(idOf("IDLE") == makeId(0, 0, 0, 0, 'I', 'D', 'L', 'E') && idOf("ABCDEFGH") == makeId('A', 'B', 'C', 'D', 'E', 'F', 'G', 'H'));
    assert(nameOf(idOfMhz(384u)) == "384MHz" && nameOf(idOfMhz(3802u)) == "3802MHz" && nameOf(idOfMhz(12345u)) == "12345MHz");
    assert(mhzOf(3801600u) == 3802u && mhzOf(384000u) == 384u);
    for (uint32_t khz = 300000u; khz <= 4400000u; khz += 19200u) {
        assert(std::fabs(65536e9 / periodOf(khz) / 1e6 - khz / 1000.0) < 0.15);
    }
    assert(periodOf(0u) == 0u);
    std::set<uint64_t> ids;
    uint32_t cores = 0u;
    for (const Channel &c : kChannels) {
        assert(strlen(c.name) <= 8u && ids.insert(idOf(c.name)).second && channelOf(idOf(c.name)) == &c);
        if (c.kind != kCoreSteps) continue;
        assert(c.which == cores++ && (c.name[0] == 'E') == (clusterOf(c.which) == 0u));
    }
    assert(cores == kCpus && channelOf(0u) == nullptr && channelOf(idOf("CPU")) == nullptr);
}

// A program on a Mac: it skips the leading IDLE and OFF, the states that follow belong to the entries of the table one by one,
// and the mean clock is weighted with the time in them.
struct Reading { double busy, mhz; };
static Reading readAs(const Accounts &a, const char *channel, const std::vector<double> &table) {
    const Channel *c = channelOf(idOf(channel));
    assert(c != nullptr);
    std::vector<std::pair<std::string, double>> states;
    for (uint32_t i = 0u; i < elementsOf(a, *c); ++i) {
        uint64_t v[4];
        values(a, *c, i, v);
        assert(v[1] == 0u && v[3] == 0u);
        states.emplace_back(nameOf(v[0]), static_cast<double>(v[2]));
    }
    size_t first = 0u;
    while (first < states.size() && (states[first].first == "IDLE" || states[first].first == "OFF")) ++first;
    assert(first == 1u && states.size() - first == table.size());
    double all = states[0].second, busy = 0.0, weighted = 0.0;
    for (size_t i = 0u; i < table.size(); ++i) {
        assert(std::fabs(atof(states[i + first].first.c_str()) - table[i]) <= 0.65);   // the state is named after its clock, in whole MHz
        busy += states[i + first].second;
        weighted += states[i + first].second * table[i];
    }
    all += busy;
    return {busy / all, busy > 0.0 ? weighted / busy : 0.0};
}
static std::vector<double> tableOf(const Accounts &a, uint32_t cluster) {   // voltage-states1 and 5
    std::vector<double> t;
    for (uint32_t i = 0u; i < a.cpu.steps[cluster]; ++i) t.push_back(65536e9 / periodOf(a.khz[cluster][i]) / 1e6);
    return t;
}

static void testAsProgram() {
    auto a = fresh();
    const std::vector<double> e = tableOf(*a, 0u), p = tableOf(*a, 1u), gpu = {160.0, 342.0, 1225.0};
    Cores t;
    a->cpu.start(t.now, t.idle);
    a->gpu.start(t.now);
    // 300 ms at 384 and 2246.4 MHz, then 100 ms at 3321.6 and 3801.6 MHz
    a->cpu.set(0u, 0u);
    a->cpu.set(1u, 3u);
    t.run(300u * kMs, {0, 0, 0, 20, 0, 0, 0, 100});
    a->cpu.close(t.now, t.idle);
    a->cpu.set(0u, 7u);
    a->cpu.set(1u, 4u);
    t.run(100u * kMs, {0, 0, 0, 60, 0, 0, 50, 100});
    a->cpu.close(t.now, t.idle);
    a->gpu.look(t.now, 400u * kMs, 100u * kMs, 3u);
    const auto near = [](double x, double y) { return std::fabs(x - y) < 0.2; };
    Reading r = readAs(*a, "ECPU3", e);                    // 60 ms and 60 ms of 400
    assert(near(100.0 * r.busy, 30.0) && near(r.mhz, (384.0 + 3321.6) / 2.0));
    r = readAs(*a, "PCPU1", p);                            // 300 and 100
    assert(near(100.0 * r.busy, 100.0) && near(r.mhz, (3.0 * 2246.4 + 3801.6) / 4.0));
    r = readAs(*a, "PCPU0", p);
    assert(near(100.0 * r.busy, 12.5) && near(r.mhz, 3801.6));
    r = readAs(*a, "ECPU0", e);
    assert(near(r.busy, 0.0));
    r = readAs(*a, "ECPU", e);
    assert(near(100.0 * r.busy, 30.0) && near(r.mhz, (384.0 + 3321.6) / 2.0));
    r = readAs(*a, "PCPU", p);
    assert(near(100.0 * r.busy, 100.0));
    r = readAs(*a, "GPUPH", gpu);
    assert(near(100.0 * r.busy, 25.0) && near(r.mhz, 1225.0));
    // nobody measures energy: one number, 0, and it is not under a name that a program takes for the cores'
    uint32_t energy = 0u;
    for (const Channel &c : kChannels) {
        if (c.kind != kNoEnergy) continue;
        uint64_t v[4] = {1u, 1u, 1u, 1u};
        values(*a, c, 0u, v);
        assert(elementsOf(*a, c) == 1u && v[0] == 0u && v[1] == 0u && v[2] == 0u && v[3] == 0u);
        assert(strstr(c.name, "CPU") == nullptr && strstr(c.name, "GPU") == nullptr);
        ++energy;
    }
    assert(energy == 1u);
    // the GPU's driver is not up: one state, off all the time
    auto dark = fresh();
    dark->gpu.steps = 1u;
    dark->gpu.start(1000u);
    dark->gpu.resting(1000u + kMs, 0u);
    r = readAs(*dark, "GPUPH", {});
    assert(near(r.busy, 0.0) && dark->gpu.state[0] == kMs);
    // no clocks known: no such channels
    const Accounts none = {};
    for (const Channel &c : kChannels) assert(c.kind == kNoEnergy || elementsOf(none, c) == 0u);
}

int main() {
    testClocks();
    testFullTable();
    testCountersThatRunAhead();
    testGpu();
    testGpuSwitchedOff();
    testRandom();
    testNames();
    testGroups();
    testAsProgram();
    puts("power_report_host_test: OK");
    return 0;
}
