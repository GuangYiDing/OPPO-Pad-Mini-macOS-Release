// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of tools/tablet/opd-sleepd/wake-dates.h: which entries of macOS's list of wakes a person has asked for, when a repeated one is due next,
// and when the tablet goes back to sleep after a wake that nobody came for. The names are those that `pmset -g sched` shows on Macs (public support
// threads), except the Clock app's, which is an assumption; the seconds since 1970 come from `date -d` with the time zone database, not from the header.
#include "../tools/tablet/opd-sleepd/wake-dates.h"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>

static int gFail = 0;
#define EXPECT_EQ(a, b) do { \
    const long long _a = static_cast<long long>(a), _b = static_cast<long long>(b); \
    if (_a != _b) { std::fprintf(stderr, "FAIL %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _a, #b, _b); ++gFail; } \
} while (0)

constexpr int64_t kSeven = 1798498800;   // 2026-12-29 07:00:00 in Shanghai

static void testWhoAsked() {
    EXPECT_EQ(wakeOfAPerson("wake", "pmset", 0, kSeven + 17, 0), 1);
    EXPECT_EQ(wakeOfAPerson("wakepoweron", "pmset", 0, kSeven, 0), 1);
    EXPECT_EQ(wakeOfAPerson("wake", "org.example.backup", 0, kSeven, 0), 1);
    for (const char *type : {"poweron", "sleep", "shutdown", "restart", ""}) EXPECT_EQ(wakeOfAPerson(type, "pmset", 1, kSeven, 0), 0);

    // the Clock app: an alarm, and a timer that ends at any second
    EXPECT_EQ(wakeOfAPerson("wake", "com.apple.alarm.user-visible-com.apple.mobiletimerd.alarm", 1, kSeven, 0), 1);
    EXPECT_EQ(wakeOfAPerson("wake", "com.apple.alarm.user-visible-com.apple.mobiletimerd.timer", 1, kSeven + 17, 0), 1);
    EXPECT_EQ(wakeOfAPerson("wake", "com.apple.alarm.user-visible-com.apple.remindd", 1, kSeven, 0), 1);

    // macOS's own
    EXPECT_EQ(wakeOfAPerson("wake", "com.apple.alarm.user-invisible-com.apple.calaccessd.alarmEngine.alarm.name", 0, kSeven, 0), 0);
    EXPECT_EQ(wakeOfAPerson("wake", "com.apple.alarm.user-visible-com.apple.CalendarNotification.EKTravelEngine.periodicRefreshTimer", 1, kSeven + 5, 0), 0);
    EXPECT_EQ(wakeOfAPerson("wake", "com.apple.alarm.user-visible-Weekly Usage Report", 1, kSeven + 1234, 0), 0);
    EXPECT_EQ(wakeOfAPerson("wake", "com.apple.alarm.user-visible-com.apple.donotdisturb.server.ScheduleLifetimeMonitor.timer", 1, kSeven, 0), 0);

    // two wakes that nobody has come for, then three
    constexpr const char *kTimer = "com.apple.alarm.user-visible-com.apple.mobiletimerd.timer";
    EXPECT_EQ(wakeOfAPerson("wake", "org.example.backup", 0, kSeven, 2), 1);
    for (const unsigned alone : {3u, 100u}) {
        EXPECT_EQ(wakeOfAPerson("wake", "org.example.backup", 0, kSeven, alone), 0);
        EXPECT_EQ(wakeOfAPerson("wake", "com.apple.alarm.user-visible-com.apple.remindd", 1, kSeven, alone), 0);
        EXPECT_EQ(wakeOfAPerson("wake", "pmset", 0, kSeven, alone), 1);
        EXPECT_EQ(wakeOfAPerson("wake", kTimer, 1, kSeven + 17, alone), 1);
        EXPECT_EQ(wakeOfAPerson("wake", kTimer, 0, kSeven + 17, alone), 0);
    }
}

static void zone(const char *tz) {
    setenv("TZ", tz, 1);
    tzset();
}
static void testRepeated() {
    constexpr int kDaily = 0x7f, kMonday = 1, kWorkdays = 0x1f, kSunday = 0x40, k7 = 7 * 60;
    zone("CST-8");   // Shanghai
    EXPECT_EQ(wakeRepeats(1798412399, k7, kDaily), 1798412400);     // one second before it, Monday 2026-12-28
    EXPECT_EQ(wakeRepeats(1798412400, k7, kDaily), 1798498800);     // it is due now: tomorrow's
    EXPECT_EQ(wakeRepeats(1798466400, k7, kDaily), 1798498800);     // Monday, 22:00
    EXPECT_EQ(wakeRepeats(1798466400, k7, kMonday), 1799017200);    // next Monday, in the new year
    EXPECT_EQ(wakeRepeats(1799017200, k7, kMonday), 1799622000);    // a whole week
    EXPECT_EQ(wakeRepeats(1798758000, k7, kWorkdays), 1799017200);  // Friday's is over: Monday's
    EXPECT_EQ(wakeRepeats(1798466400, k7, 0), 0);
    EXPECT_EQ(wakeRepeats(1798466400, -1, kDaily), 0);
    EXPECT_EQ(wakeRepeats(1798466400, 24 * 60, kDaily), 0);
    zone("EST5EDT,M3.2.0,M11.1.0");   // New York, over both changes of the clock: seven o'clock stays seven o'clock
    EXPECT_EQ(wakeRepeats(1804957200, k7, kDaily), 1805022000);
    EXPECT_EQ(wakeRepeats(1825516800, k7, kSunday), 1825588800);
}

static void testEarliest() {
    EXPECT_EQ(wakeSooner(0, 0, 100), 0);
    EXPECT_EQ(wakeSooner(0, 200, 100), 200);
    EXPECT_EQ(wakeSooner(200, 0, 100), 200);
    EXPECT_EQ(wakeSooner(300, 200, 100), 200);
    EXPECT_EQ(wakeSooner(200, 300, 100), 200);
    EXPECT_EQ(wakeSooner(99, 300, 100), 300);     // over
    EXPECT_EQ(wakeSooner(100, 99, 100), 0);
}

static void testPassedInTheDark() {
    constexpr int64_t next = kSeven + 86400, lit = INT64_MAX;
    EXPECT_EQ(wakeToSay(0, kSeven - 100, kSeven, next), next);                      // nothing said yet
    EXPECT_EQ(wakeToSay(kSeven, kSeven - 100, kSeven - 1, kSeven), kSeven);         // still to come
    EXPECT_EQ(wakeToSay(kSeven, kSeven - 100, kSeven - 50, next), next);            // and somebody has taken it back since
    EXPECT_EQ(wakeToSay(kSeven, kSeven - 100, kSeven, next), kSeven);               // it has just passed
    EXPECT_EQ(wakeToSay(kSeven, kSeven - 100, kSeven + 599, next), kSeven);
    EXPECT_EQ(wakeToSay(kSeven, kSeven - 100, kSeven + 600, next), next);           // the kernel does not make up for this one any more
    EXPECT_EQ(wakeToSay(kSeven, kSeven, kSeven + 5, next), kSeven);
    EXPECT_EQ(wakeToSay(kSeven, kSeven + 1, kSeven + 5, next), next);               // passed with a lit screen, dark only since
    EXPECT_EQ(wakeToSay(kSeven, lit, kSeven + 5, next), next);
    EXPECT_EQ(wakeToSay(kSeven, lit, kSeven + 5, 0), 0);
}

static void testNobodyComes() {
    // Switched off by hand long before: untouched for longer than the screen is lit.
    EXPECT_EQ(wakeLeftAlone(0.0, 40.0), 121);
    EXPECT_EQ(wakeLeftAlone(119.5, 157.0), 1);
    EXPECT_EQ(wakeLeftAlone(120.0, 158.0), 0);
    EXPECT_EQ(wakeLeftAlone(86400.0, 86438.0), 0);
    // The wake itself counted as a key, some seconds after the screen was lit.
    EXPECT_EQ(wakeLeftAlone(130.0, 124.0), 0);
    EXPECT_EQ(wakeLeftAlone(130.0, 115.0), 0);
    // Touched later, and not again for an hour: somebody reads.
    EXPECT_EQ(wakeLeftAlone(130.0, 114.0), -1);
    EXPECT_EQ(wakeLeftAlone(61.0, 1.0), -1);
    EXPECT_EQ(wakeLeftAlone(3660.0, 3600.0), -1);
    // Nothing is known: nobody.
    EXPECT_EQ(wakeLeftAlone(10.0, -1.0), 111);
    EXPECT_EQ(wakeLeftAlone(130.0, -1.0), 0);
}

static void testSaidAsItGoesDark() {
    EXPECT_EQ(wakeSayAnew(0, kSeven), 1);
    EXPECT_EQ(wakeSayAnew(kSeven, kSeven - 1), 1);     // still to come, and perhaps taken back since
    EXPECT_EQ(wakeSayAnew(kSeven, kSeven), 0);         // a sleep that is on its way makes up for it
    EXPECT_EQ(wakeSayAnew(kSeven, kSeven + 599), 0);
    EXPECT_EQ(wakeSayAnew(kSeven, kSeven + 600), 1);
}

static void testWhoseKey() {
    EXPECT_EQ(wakeHands(5.0, -1.0, 90.0), 5.0);        // the driver has sent none: a keyboard over Bluetooth, which the driver does not see
    EXPECT_EQ(wakeHands(0.5, -1.0, 90.0), 0.5);
    EXPECT_EQ(wakeHands(5.0, 40.0, 90.0), 5.0);        // a person, after the driver's own key
    EXPECT_EQ(wakeHands(40.9, 40.0, 90.0), 90.0);      // the driver's own
    EXPECT_EQ(wakeHands(40.0, 41.9, 90.0), 90.0);
    EXPECT_EQ(wakeHands(40.0, 42.0, 90.0), 40.0);
    EXPECT_EQ(wakeHands(42.0, 40.0, 90.0), 42.0);
    EXPECT_EQ(wakeHands(40.0, 40.0, 40.0), 40.0);      // the power button: both at once
    EXPECT_EQ(wakeHands(40.0, 40.0, -1.0), -1.0);
    EXPECT_EQ(wakeHands(-1.0, 40.0, 7.0), 7.0);        // macOS does not say
    EXPECT_EQ(wakeHands(-1.0, -1.0, -1.0), -1.0);
}

int main() {
    testSaidAsItGoesDark();
    testWhoseKey();
    testWhoAsked();
    testRepeated();
    testEarliest();
    testPassedInTheDark();
    testNobodyComes();
    if (gFail) { std::fprintf(stderr, "wake_dates_host_test: %d failure(s)\n", gFail); return 1; }
    std::printf("wake_dates_host_test: ALL PASSED (who asked, repeated wakes, the earliest, passed in the dark, said as it goes dark, whose key, nobody comes)\n");
    return 0;
}
