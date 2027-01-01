// SPDX-License-Identifier: BSD-2-Clause-Patent
// wake-dates.h: which of the wakes in macOS's list a person has asked for, and what follows from one (opd-sleepd.c, tests/wake_dates_host_test.cpp).
// All times are seconds since 1970, UTC.
#pragma once
#include <stdint.h>
#include <string.h>
#include <time.h>

// One entry of `pmset -g sched`: its type, who has scheduled it, and whether that program says that a person will notice it ("User visible").
// Most entries are macOS's own housekeeping (mail, calendars, reports); each would cost a wake, and nobody misses them until the tablet is used again.
// alone: so many of these wakes in a row have found nobody. From kWakesAlone on only the Clock app and pmset count, until somebody has been there: a
// program that wakes the tablet every few minutes would light the screen all night.
enum { kWakesAlone = 3 };
static inline int wakeOfAPerson(const char *type, const char *by, int visible, int64_t at, unsigned alone) {
    if (strcmp(type, "wake") != 0 && strcmp(type, "wakepoweron") != 0) return 0;   // not: sleep, shutdown, restart, poweron
    if (alone >= kWakesAlone && strcmp(by, "pmset") != 0 && !strstr(by, "mobiletimer")) return 0;
    if (strncmp(by, "com.apple.", 10) != 0) return 1;                             // pmset, or a program somebody has installed
    if (!visible || strstr(by, "donotdisturb")) return 0;                         // a Focus that begins or ends needs no screen
    return strstr(by, "mobiletimer") != NULL || at % 60 == 0;                     // the Clock app, whose timers end at any second; or a set time of day
}

// The next time of `pmset repeat`: minutes after midnight, days from bit 0 = Monday to bit 6 = Sunday, both as the clock on the wall shows them.
static inline int64_t wakeRepeats(int64_t now, int minutes, int days) {
    if (minutes < 0 || minutes >= 24 * 60) return 0;
    const time_t t = (time_t)now;
    for (int d = 0; d <= 7; ++d) {
        struct tm day;
        if (!localtime_r(&t, &day)) return 0;
        day.tm_mday += d;
        day.tm_hour = minutes / 60;
        day.tm_min = minutes % 60;
        day.tm_sec = 0;
        day.tm_isdst = -1;
        const time_t at = mktime(&day);   // fills in the weekday
        if (at != (time_t)-1 && (int64_t)at > now && ((days >> ((day.tm_wday + 6) % 7)) & 1)) return (int64_t)at;
    }
    return 0;
}

// The earlier of two dates that are still to come, 0 = none.
static inline int64_t wakeSooner(int64_t a, int64_t b, int64_t now) {
    if (a <= now) a = 0;
    if (b <= now) b = 0;
    return a == 0 || (b != 0 && b < a) ? b : a;
}

// The date to say before a sleep: next, or the one said before (told), when that has passed since `from` without a wake: the tablet was awake with a dark
// screen just then, and the kernel makes up for it at once, if it is not older than that. from: when the screen went dark. A date that passed while it was lit
// has been seen.
enum { kWakeMadeUpS = 600 };   // as opd2515_sleep::kJustPassedS
static inline int64_t wakeToSay(int64_t told, int64_t from, int64_t now, int64_t next) {
    return told > 0 && told >= from && told <= now && now - told < kWakeMadeUpS ? told : next;
}

// The screen has just gone dark. May the date said before (told) be said anew now? Not while it has only just passed: a sleep may be on its way that makes up for it.
static inline int wakeSayAnew(int64_t told, int64_t now) { return !(told > 0 && told <= now && now - told < kWakeMadeUpS); }

// Seconds since a person's last touch or key, < 0 = unknown. idle: as macOS counts it, where the key that the driver itself sends to light the display counts as
// well; pulse: seconds since the last one of those; input: since the last button or touch as the driver has it, where it does not. < 0 = unknown, each.
static inline double wakeHands(double idle, double pulse, double input) {
    return idle < 0 || (pulse >= 0 && idle - pulse < 2 && pulse - idle < 2) ? input : idle;
}

// A date has lit the screen, `lit` seconds ago. How many seconds until the tablet may sleep again: 0 = now, -1 = somebody has come. idle: seconds since the
// last touch or key, < 0 = unknown, which is nobody: a screen that stays lit empties the battery. The wake itself counts as a key and takes a moment, so
// what comes in its first seconds is not taken for a person.
enum { kWakeStayS = 120, kWakeSlackS = 15 };
static inline int wakeLeftAlone(double lit, double idle) {
    if (idle >= 0 && idle + kWakeSlackS < lit) return -1;
    return lit < kWakeStayS ? (int)(kWakeStayS - lit) + 1 : 0;
}
