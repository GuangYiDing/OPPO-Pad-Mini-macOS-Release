// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of tools/tablet/opd-sleepd/sleep-holders.h: how long a program may keep the tablet awake behind a dark screen. The first case is the
// program that emptied a tablet in a night: a phone link that asked from its start on and never let go.
#include "../tools/tablet/opd-sleepd/sleep-holders.h"

#include <cstdio>
#include <initializer_list>

static int gFail = 0;
#define EXPECT_EQ(a, b) do { \
    const long long _a = static_cast<long long>(a), _b = static_cast<long long>(b); \
    if (_a != _b) { std::fprintf(stderr, "FAIL %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _a, #b, _b); ++gFail; } \
} while (0)

constexpr double kTen = 600;
constexpr int kLink = 1055, kSync = 6193, kLoad = 700;

// One look at a tablet where only `pid` asks (0 = nobody). Does it stay awake?
static int look(SleepHolders &s, double now, double dark, int pid, double limit = kTen) {
    holdersLook(&s, now, dark);
    const int stays = pid != 0 && holderCounts(&s, pid, limit);
    holdersLooked(&s);
    return stays;
}

static void testAsksForEver() {
    static SleepHolders s;
    double now = 1000, dark = now;
    int looks = 0;
    for (now += 10; looks < 1000 && look(s, now, dark, kLink); now += 30) ++looks;
    EXPECT_EQ(now - dark, 610);   // ten minutes after it was first met, not a night
    EXPECT_EQ(looks, 20);
    EXPECT_EQ(look(s, now + 10, dark, kLink), 0);

    dark = now + 7200;            // used for two hours, then dark again: it has never let go
    EXPECT_EQ(look(s, dark + 10, dark, kLink), 0);

    EXPECT_EQ(look(s, dark + 40, dark, 0), 0);   // it lets go, and asks anew later
    EXPECT_EQ(look(s, dark + 70, dark, kLink), 1);
}

// With a lit screen or on the charger nobody's minutes run, but whoever lets go there has let go.
static void testLetsGoWhileLit() {
    static SleepHolders s;
    EXPECT_EQ(holdersAny(&s), 0);
    for (double now = 10; now <= 700; now += 30) (void)look(s, now, 0, kLoad);
    EXPECT_EQ(look(s, 710, 0, kLoad), 0);             // used up
    EXPECT_EQ(look(s, 800, 800, kLoad, 0), 1);        // on the charger: no end, and still known
    EXPECT_EQ(holdersAny(&s), 1);
    EXPECT_EQ(look(s, 900, 890, kLoad), 0);           // it has not let go
    EXPECT_EQ(look(s, 960, 960, 0, 0), 0);            // gone
    EXPECT_EQ(holdersAny(&s), 0);
    EXPECT_EQ(look(s, 1010, 1000, kLoad), 1);         // a new job, with minutes of its own
    EXPECT_EQ(look(s, 1100, 1100, kLink, 0), 1);      // a look without an end makes no entries
    EXPECT_EQ(holdersAny(&s), 0);
}

static void testLitTimeDoesNotCount() {
    static SleepHolders s;
    EXPECT_EQ(look(s, 110, 100, kLoad), 1);
    EXPECT_EQ(look(s, 400, 100, kLoad), 1);          // 290 s so far
    EXPECT_EQ(look(s, 9010, 9000, kLoad), 1);        // lit for hours meanwhile: 300 s
    EXPECT_EQ(look(s, 9300, 9000, kLoad), 1);        // 590 s
    EXPECT_EQ(look(s, 9310, 9000, kLoad), 0);        // 600 s
}

static void testSideBySide() {
    static SleepHolders s;
    for (double now = 10; now <= 600; now += 30) {
        holdersLook(&s, now, 0);
        EXPECT_EQ(holderCounts(&s, kLink, kTen), 1);
        EXPECT_EQ(holderCounts(&s, kLink, kTen), 1);   // asks twice: its time counts once
        EXPECT_EQ(holderCounts(&s, kLoad, kTen), 1);
        holdersLooked(&s);
    }
    holdersLook(&s, 610, 0);
    EXPECT_EQ(holderCounts(&s, kLink, kTen), 0);       // both at the same moment, not one after the other
    EXPECT_EQ(holderCounts(&s, kLoad, kTen), 0);
    EXPECT_EQ(holderCounts(&s, kSync, kTen), 1);       // one that has just come
    holdersLooked(&s);
}

static void testNoLimit() {
    static SleepHolders s;
    for (double now = 10; now < 40000; now += 30) EXPECT_EQ(look(s, now, 0, kLink, 0), 1);
    EXPECT_EQ(holderNoLimit("coreaudiod"), 1);
    EXPECT_EQ(holderNoLimit("caffeinate"), 1);
    EXPECT_EQ(holderNoLimit("opd-hotspot"), 1);
    for (const char *who : {"oplus_remote_service", "bluetoothd", "powerd", "apsd", ""}) EXPECT_EQ(holderNoLimit(who), 0);
}

static void testFull() {
    static SleepHolders s;
    holdersLook(&s, 10, 0);
    for (int pid = 1; pid <= kHoldersMax; ++pid) EXPECT_EQ(holderCounts(&s, pid, kTen), 1);
    EXPECT_EQ(holderCounts(&s, 9999, kTen), 0);
    holdersLooked(&s);
    EXPECT_EQ(look(s, 40, 0, 0), 0);
    EXPECT_EQ(look(s, 70, 0, 9999), 1);   // the others have gone
}

int main() {
    testAsksForEver();
    testLetsGoWhileLit();
    testLitTimeDoesNotCount();
    testSideBySide();
    testNoLimit();
    testFull();
    if (gFail != 0) { std::fprintf(stderr, "sleep_holders_host_test: %d FAILED\n", gFail); return 1; }
    std::printf("PASS: sleep_holders_host_test\n");
    return 0;
}
