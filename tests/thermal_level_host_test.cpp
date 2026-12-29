// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for Opd2515ThermalLevel.h: what macOS hears of our thermal policy's level, and the lists that thermalmonitord reads. The levels are those of
// Apple's public header libkern/OSThermalNotification.h, the calls and their sizes those of the port that runs on the OnePlus Pad 3 Pro
// (zhangxucheng018/UniXNU-iceland, package/power/IcelandThermalLevel.cpp).
#include "../board/opd2515/package/Opd2515ThermalLevel.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>
using namespace opd2515_thermal_level;

// The kernel's two calls. Only the clock that goes on in sleep is here: with the other one this does not link.
static uint64_t clockNs = 5000000000ull;
extern "C" uint64_t mach_continuous_time(void) { return clockNs / 40; }             // 25 MHz, for the test
extern "C" void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * 40; }
static void pass(uint64_t ms) { clockNs += ms * 1000000ull; }

// OSThermalNotification.h, macOS: kOSThermalPressureLevelNominal, Moderate, Heavy, Trapping, Sleeping count from 0.
enum : uint32_t { nominal, moderate, heavy, trapping, sleeping };
static_assert(kNominal == nominal && kModerate == moderate && kHeavy == heavy && kTrapping == trapping, "the levels of the public header");

// The policy speaks ten times a second.
struct Tablet {
    Slow s = {};
    uint64_t now = 5000;
    std::vector<int> changes;
    void run(uint32_t policy, uint32_t ms) {
        for (const uint64_t end = now + ms; now < end; now += 100) {
            const int before = s.level;
            s.hear(policy, now);
            if (s.level != before) changes.push_back(s.level);
        }
    }
    uint32_t macos() const { return told(s.level, s.heardMs, now); }
};

static void testLasting() {
    Tablet t;
    t.run(0, 60000); assert(t.macos() == nominal && t.changes.empty());
    t.run(1, 2900);  assert(t.macos() == nominal);
    t.run(1, 300);   assert(t.macos() == moderate);
    t.run(3, 20000); assert(t.macos() == trapping && (t.changes == std::vector<int>{1, 2, 3}));      // one step at a time
    t.run(3, 3600000); assert(t.macos() == trapping);                                                  // and never "sleeping"
    t.changes.clear();
    t.run(0, 14900); assert(t.macos() == trapping);
    t.run(0, 300);   assert(t.macos() == heavy);
    t.run(0, 30000); assert(t.macos() == nominal && (t.changes == std::vector<int>{2, 1, 0}));
}

static void testShort() {
    // An hour of short peaks, as when windows open: two seconds hot, five seconds not.
    Tablet t;
    for (int i = 0; i < 500; ++i) { t.run(2, 2000); t.run(0, 5000); }
    assert(t.macos() == nominal && t.changes.empty());
    // A lasting load that dips for a moment stays what it is.
    t.run(2, 10000); assert(t.macos() == heavy);
    t.changes.clear();
    for (int i = 0; i < 100; ++i) { t.run(1, 5000); t.run(2, 1000); }
    assert(t.changes.empty() && t.macos() == heavy);
}

static void testSilence() {
    Tablet t;
    t.run(3, 20000);
    const uint64_t last = t.s.heardMs;
    assert(told(t.s.level, last, last + 9999) == trapping && told(t.s.level, last, last + 10000) == nominal);   // the policy was switched off
    assert(told(3, 0, 50) == nominal);                                                                          // it has never spoken
    t.now = last + 8 * 3600000ull;                                                                              // a night's sleep: begins from cool again
    t.run(3, 100);  assert(t.macos() == nominal);
    t.run(3, 3100); assert(t.macos() == moderate);
    Tablet odd; odd.run(200, 20000); assert(odd.macos() == trapping);
}

static void testCalls() {
    // {bytes in, bytes out} of the four calls: how many keys (one number, no bytes), their names, their values, write.
    const uint32_t calls[4][2] = {{0, 0}, {0, 60}, {0, 60}, {88, 0}};
    assert(kSelectors == 4 && kCount == 0 && kListBytes == calls[kKeys][1] && kListBytes == calls[kValues][1] && kWriteBytes == calls[kWrite][0]);
    uint32_t out[kSlots];
    std::memset(out, 0xff, sizeof(out));
    list(out, kKey);
    assert(sizeof(out) == 60 && out[0] == (uint32_t('m') << 24 | uint32_t('T') << 16 | uint32_t('P') << 8 | 'L'));
    for (uint32_t i = 1; i < kSlots; ++i) assert(out[i] == 0);
    uint8_t in[88] = {};
    for (int n = 0; n < 256; ++n) { in[0] = static_cast<uint8_t>(n); assert(writeOk(in, 88) == (n <= 5)); }
    in[0] = 1; assert(!writeOk(in, 87) && !writeOk(nullptr, 88));
}

static void policy(Mac &m, uint32_t level, uint32_t ms) { for (uint32_t i = 0; i < ms; i += 100) { pass(100); m.hear(level); } }

static void testSleep() {
    static Mac m;
    assert(m.now() == nominal);
    policy(m, 3, 20000); assert(m.now() == trapping);
    pass(9900); assert(m.now() == trapping);
    pass(8 * 3600000ull); assert(m.now() == nominal);                      // asked right after the wake, before the policy has spoken
    pass(100); m.hear(0); assert(m.now() == nominal);                      // and the old level does not come back with its first word
    policy(m, 1, 3200); assert(m.now() == moderate);
}

static void testForce() {
    static Mac m;
    Force f = {9, 9};
    for (const char *bad : {"", "4 10", "1", "1 ", "1 121", "1 9x", "-1 5", "1  5", "11 5", "2 4294967297"}) assert(!forceParse(bad, f) && f.level == 9);
    assert(!forceParse(nullptr, f));
    for (uint32_t level = 0; level <= 3; ++level) {
        const char text[] = {char('0' + level), ' ', '1', '2', '0', 0};
        assert(forceParse(text, f) && f.level == level && f.seconds == 120);
        policy(m, 0, 1000); m.force(f);
        assert(m.now() == level && m.testMs() == 120000);
        policy(m, 0, 119900); assert(m.now() == level);
        policy(m, 0, 100);    assert(m.now() == nominal && m.testMs() == 0);   // by itself
    }
    policy(m, 2, 10000); m.force({0, 60}); assert(m.now() == nominal && m.slow.level == heavy);   // the policy's own level is not touched
    m.force({0, 0}); assert(m.now() == heavy);
    m.force({3, 60}); m.force({3, 0}); assert(m.now() == heavy && m.testMs() == 0);
    m.force({3, 60}); pass(3600000); assert(m.now() == nominal);              // a sleep ends it
}

int main() {
    testLasting();
    testShort();
    testSilence();
    testCalls();
    testSleep();
    testForce();
    std::puts("thermal_level_host_test: ok");
}
