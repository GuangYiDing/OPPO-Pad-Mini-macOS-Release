// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-sleepd: puts the OPPO Pad Mini (OPD2515) to sleep some seconds after its screen went off, unless something on it still needs it awake.
//
// The power key and the cover turn the panel off below macOS, which goes on believing that its display is lit and would never sleep by
// itself. This daemon waits inside the kernel (kern.opd2515.screen_wait, no polling) for the screen to change, looks who holds a power
// assertion (music, a download, caffeinate, ...) and otherwise calls IOPMSleepSystem.
//
// Before every sleep, also one that somebody else has begun, it tells the kernel when a person wants the tablet awake again: an alarm, `pmset schedule
// wake` (wake-dates.h). The kernel then wakes it with the screen on. When nobody comes for that, the tablet goes back to sleep after two minutes; that
// is the only time this program puts it to sleep with a lit screen.
//
//   opd-sleepd [-g seconds] [-r seconds] [-a] [-n]
//     -g  grace after the screen went off or after a wake with the screen still off (10)     -r  look again this often while something is busy (30)
//     -a  also on external power (without it only on battery)                                -n  only say what would happen
// Build on the tablet: clang -O2 -Wall -o opd-sleepd opd-sleepd.c -framework IOKit -framework CoreFoundation
#include "wake-dates.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <libproc.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static void say(const char *what, const char *detail) {
    static char last[256];
    char line[256];
    snprintf(line, sizeof(line), "%s%s%s", what, detail[0] ? ": " : "", detail);
    if (strcmp(line, last) == 0) return;   // the log only gets changes
    strlcpy(last, line, sizeof(last));
    char at[32];
    const time_t now = time(NULL);
    struct tm tm;
    strftime(at, sizeof(at), "%m-%d %H:%M:%S", localtime_r(&now, &tm));
    printf("%s %s\n", at, line);
    fflush(stdout);
    if (ftello(stdout) > 512 * 1024) { rewind(stdout); (void)ftruncate(fileno(stdout), 0); }
}

// *now is the screen's state (bit 0 = off), after waiting up to ms for another one than `seen`.
static int screenWait(uint32_t seen, uint32_t ms, uint32_t *now) {
    uint32_t ask[2] = {seen, ms};
    size_t len = sizeof(*now);
    return sysctlbyname("kern.opd2515.screen_wait", now, &len, ask, sizeof(ask));
}

// Has the kernel's sleep driver said that it is ready? Without it IOPMSleepSystem would only be refused.
static int kernelReady(void) {
    char text[1024] = "";
    size_t len = sizeof(text) - 1;
    return sysctlbyname("kern.opd2515.sleep_status", text, &len, NULL, 0) == 0 && strncmp(text, "stage=2 ", 8) == 0;
}

// The torch may burn on behind a dark screen, but not in a sleep. It goes off by itself after some minutes.
static int torchOn(void) {
    int level = 0;
    size_t len = sizeof(level);
    return sysctlbyname("kern.opd2515.torch_level", &level, &len, NULL, 0) == 0 && level > 0;
}

// ---- Wakes that a person has asked for ----
// powerd hands the kernel one date for each sleep, the earliest of everybody's. That is mostly one of macOS's own (mail, network leases), and a person's
// later date is not in it. So the whole list is looked through here.
extern CFDictionaryRef IOPMCopyRepeatingPowerEvents(void);   // `pmset repeat`; pmset itself asks in this way

static void wordOf(CFDictionaryRef one, CFStringRef key, char *out, size_t size) {   // of a long one the beginning
    CFStringRef v = CFDictionaryGetValue(one, key);
    CFIndex n = 0;
    if (v && CFGetTypeID(v) == CFStringGetTypeID())
        CFStringGetBytes(v, CFRangeMake(0, CFStringGetLength(v)), kCFStringEncodingUTF8, '?', 0, (UInt8 *)out, (CFIndex)size - 1, &n);
    out[n] = 0;
}
static int numberOf(CFDictionaryRef one, CFStringRef key) {
    CFNumberRef v = CFDictionaryGetValue(one, key);
    int n = -1;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberIntType, &n);
    return n;
}
static int isTrue(CFTypeRef v) {
    int n = 0;
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) return CFBooleanGetValue(v);
    return v && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberIntType, &n) && n != 0;
}
static _Atomic unsigned gAlone;   // so many wakes by a date in a row have found nobody
static int64_t toldDate(void) {   // 0 = none, or it has ended a sleep, or a kernel that does not know this
    int64_t date = 0;
    size_t len = sizeof(date);
    return sysctlbyname("kern.opd2515.sleep_until", &date, &len, NULL, 0) == 0 && len == sizeof(date) ? date : 0;
}
static int64_t nextWake(int64_t now, char *who, size_t size) {   // who: has asked for it
    int64_t next = 0;
    char type[32], by[256];
    CFArrayRef all = IOPMCopyScheduledPowerEvents();
    who[0] = 0;
    if (!all) next = wakeSooner(0, toldDate(), now);   // none at all, or powerd has not answered. macOS always has some: rather one wake too many than an alarm that is missed
    for (CFIndex i = 0, n = all ? CFArrayGetCount(all) : 0; i < n; ++i) {
        CFDictionaryRef one = CFArrayGetValueAtIndex(all, i);
        if (CFGetTypeID(one) != CFDictionaryGetTypeID()) continue;
        CFDateRef at = CFDictionaryGetValue(one, CFSTR(kIOPMPowerEventTimeKey));
        if (!at || CFGetTypeID(at) != CFDateGetTypeID()) continue;
        const double s = CFDateGetAbsoluteTime(at) + kCFAbsoluteTimeIntervalSince1970;
        if (!(s > 0 && s < 1e11)) continue;
        const int64_t date = (int64_t)(s + 0.5);
        wordOf(one, CFSTR(kIOPMPowerEventTypeKey), type, sizeof(type));
        wordOf(one, CFSTR(kIOPMPowerEventAppNameKey), by, sizeof(by));
        if (wakeOfAPerson(type, by, isTrue(CFDictionaryGetValue(one, CFSTR("UserVisible"))), date, gAlone) && wakeSooner(next, date, now) != next) {
            next = wakeSooner(next, date, now);
            strlcpy(who, by, size);
        }
    }
    if (all) CFRelease(all);
    CFDictionaryRef repeating = IOPMCopyRepeatingPowerEvents(), on = repeating ? CFDictionaryGetValue(repeating, CFSTR("RepeatingPowerOn")) : NULL;
    if (on && CFGetTypeID(on) == CFDictionaryGetTypeID()) {
        wordOf(on, CFSTR(kIOPMPowerEventTypeKey), type, sizeof(type));
        tzset();   // another time zone moves these
        const int64_t date = wakeOfAPerson(type, "pmset", 0, 0, 0) ? wakeRepeats(now, numberOf(on, CFSTR(kIOPMPowerEventTimeKey)), numberOf(on, CFSTR("weekdays"))) : 0;
        if (wakeSooner(next, date, now) != next) {
            next = date;
            strlcpy(who, "pmset repeat", size);
        }
    }
    if (repeating) CFRelease(repeating);
    return next;
}
static int tell(int64_t date) { return sysctlbyname("kern.opd2515.sleep_until", NULL, NULL, &date, sizeof(date)) == 0; }
static _Atomic int64_t gDarkSince = INT64_MAX;   // seconds since 1970, INT64_MAX = the screen is lit
static int64_t tellDate(char *who, size_t size) {
    const int64_t now = (int64_t)time(NULL), next = nextWake(now, who, size), date = wakeToSay(toldDate(), gDarkSince, now, next);
    if (date != next) who[0] = 0;
    return tell(date) ? date : 0;
}
// Nobody puts the tablet back to sleep any more: without this program no date ends a sleep.
static void onEnd(void *ctx) {
    (void)ctx;
    (void)tell(0);
    exit(0);
}
// A sleep that somebody else begins: the Apple menu, macOS itself, `pmset sleepnow`.
static io_connect_t gRoot;
static void onPower(void *ctx, io_service_t root, natural_t what, void *arg) {
    (void)ctx;
    (void)root;
    char who[256];
    if (what == kIOMessageSystemWillSleep) (void)tellDate(who, sizeof(who));
    if (what == kIOMessageSystemWillSleep || what == kIOMessageCanSystemSleep) IOAllowPowerChange(gRoot, (long)arg);
}

// Seconds since the last touch, key or pointer movement; -1 = unknown.
static double idleSeconds(void) {
    static io_service_t hid;
    if (!hid) hid = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("IOHIDSystem"));
    CFNumberRef v = hid ? IORegistryEntryCreateCFProperty(hid, CFSTR("HIDIdleTime"), NULL, 0) : NULL;
    int64_t ns = -1;
    if (v) { CFNumberGetValue(v, kCFNumberSInt64Type, &ns); CFRelease(v); }
    return ns < 0 ? -1.0 : (double)ns / 1e9;
}

// One of the driver's ages in seconds: " inputAge=" the last button or touch, " pulseAge=" the last key it sent itself, " lastWakeAge=" the screen was lit. -1 = unknown.
static double driverSeconds(const char *what) {
    char text[768] = "";
    size_t len = sizeof(text) - 1;
    if (sysctlbyname("kern.opd2515.idle_display_status", text, &len, NULL, 0) != 0) return -1.0;
    const char *at = strstr(text, what);
    const unsigned long long s = at ? strtoull(at + strlen(what), NULL, 10) : ~0ull;
    return s < 1u << 30 ? (double)s : -1.0;
}

// The number of the last sleep, when a date has ended it; 0 = something else has.
static unsigned long sleepEndedByDate(void) {
    char text[1024] = "";
    size_t len = sizeof(text) - 1;
    if (sysctlbyname("kern.opd2515.sleep_status", text, &len, NULL, 0) != 0 || !strstr(text, " woke=schedule ")) return 0;
    const char *at = strstr(text, " sleeps=");
    return at ? strtoul(at + 8, NULL, 10) : 0;
}
static double upSeconds(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }   // stands still in a sleep

static unsigned long gSeen;   // the last such sleep that somebody has come for
static double gLitAt;         // upSeconds() when the screen was lit, or a later date passed; 0 = not looked at yet
static int64_t gComing;       // the next date, as the screen was looked at last
static void somebodyCame(void) {
    gSeen = sleepEndedByDate();
    gAlone = 0;
}
// The screen is lit. Has a date lit it, and has nobody come since? Seconds until the tablet may go back to sleep, 0 = now; -1 = no. By the time the
// screen is lit, not by the date: the way down may have taken long, and the clock may be behind for a moment after a wake. A second date that passes
// meanwhile gets its own two minutes.
static int leftAlone(void) {
    const unsigned long sleep = sleepEndedByDate();
    if (sleep == 0) gAlone = 0;   // a button, a finger, the cover, a charger
    if (sleep == 0 || sleep == gSeen) return -1;
    const double hands = wakeHands(idleSeconds(), driverSeconds(" pulseAge="), driverSeconds(" inputAge="));
    if (wakeLeftAlone(upSeconds() - gLitAt, hands) < 0) { somebodyCame(); return -1; }
    const int64_t now = (int64_t)time(NULL), late = now - gComing;
    if (gComing > 0 && late >= 0 && (double)late < upSeconds() - gLitAt) {
        gLitAt = upSeconds() - (double)late;
        ++gAlone;   // one more that has found nobody, or a program with a date every minute keeps the screen lit
    }
    char who[256];
    gComing = nextWake(now, who, sizeof(who));
    const int left = wakeLeftAlone(upSeconds() - gLitAt, hands);
    return left;
}

static int onBattery(void) {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return 0;
    CFStringRef type = IOPSGetProvidingPowerSourceType(info);
    const int battery = type && CFEqual(type, CFSTR(kIOPMBatteryPowerKey));
    CFRelease(info);
    return battery;
}

// The first process that needs the system (or, with lit = 1, the display) awake, as text; 0 = nobody. powerd's own assertion for the "lit" display does
// not count.
static int busy(int lit, char *who, size_t size) {
    CFDictionaryRef all = NULL;
    if (IOPMCopyAssertionsByProcess(&all) != kIOReturnSuccess) { strlcpy(who, "no answer from powerd", size); return 1; }
    if (!all) return 0;
    int found = 0;
    const CFIndex n = CFDictionaryGetCount(all);
    const void **pids = calloc((size_t)n + 1, sizeof(*pids)), **lists = calloc((size_t)n + 1, sizeof(*lists));
    if (pids && lists) CFDictionaryGetKeysAndValues(all, pids, lists);
    for (CFIndex i = 0; pids && lists && i < n && !found; ++i) {
        int pid = 0;
        CFNumberGetValue(pids[i], kCFNumberIntType, &pid);
        for (CFIndex k = 0; k < CFArrayGetCount(lists[i]) && !found; ++k) {
            CFDictionaryRef a = CFArrayGetValueAtIndex(lists[i], k);
            CFStringRef type = CFDictionaryGetValue(a, kIOPMAssertionTypeKey), name = CFDictionaryGetValue(a, kIOPMAssertionNameKey);
            CFNumberRef level = CFDictionaryGetValue(a, kIOPMAssertionLevelKey);
            int on = 0;
            if (level) CFNumberGetValue(level, kCFNumberIntType, &on);
            if (!type || !on) continue;
            if (!CFEqual(type, CFSTR("PreventUserIdleSystemSleep")) && !CFEqual(type, CFSTR("NoIdleSleepAssertion")) &&
                !CFEqual(type, CFSTR("PreventSystemSleep")) &&
                !(lit && (CFEqual(type, CFSTR("PreventUserIdleDisplaySleep")) || CFEqual(type, CFSTR("NoDisplaySleepAssertion"))))) continue;
            char proc[64] = "?", text[128] = "";
            proc_name(pid, proc, sizeof(proc));
            if (name) CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8);
            if (strcmp(proc, "powerd") == 0 && strstr(text, "display is on")) continue;
            snprintf(who, size, "%s (%d) %s", proc, pid, text);
            found = 1;
        }
    }
    free(pids);
    free(lists);
    CFRelease(all);
    return found;
}

// opd-unlockd stops audiomxd (SIGSTOP) while the login window spins it. A media player then waits for audiomxd inside its answer to "going to
// sleep", and the system waits 30 s for the player. So it runs again just before; opd-unlockd notices that by itself.
static void freeAudio(void) {
    pid_t pids[4096];
    const int n = proc_listallpids(pids, sizeof(pids));
    for (int i = 0; i < n; ++i) {
        struct proc_bsdinfo bi;
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) != (int)sizeof(bi)) continue;
        if (strcmp(bi.pbi_comm, "audiomxd") != 0 || bi.pbi_status != SSTOP) continue;
        kill(pids[i], SIGCONT);
        usleep(1500000);
        return;
    }
}

// A stick, a keyboard or a hub on the USB port: nobody has tested yet that they survive a sleep, so only the user's own command puts the
// tablet to sleep then.
static int usbDevice(void) {
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching("IOUSBHostDevice"), &it) != kIOReturnSuccess) return 0;
    const io_object_t one = IOIteratorNext(it);
    if (one) IOObjectRelease(one);
    IOObjectRelease(it);
    return one != IO_OBJECT_NULL;
}

static IOReturn goToSleep(io_connect_t pm, const char *why) {
    char text[320] = "", who[256] = "";
    const time_t date = (time_t)tellDate(who, sizeof(who));
    struct tm tm;
    if (date > 0) {
        const size_t n = strftime(text, sizeof(text), "the next wake is due %m-%d %H:%M:%S", localtime_r(&date, &tm));
        if (who[0]) snprintf(text + n, sizeof(text) - n, ", asked for by %s", who);
    }
    say(why, text);
    const IOReturn rc = IOPMSleepSystem(pm);
    if (rc != kIOReturnSuccess) { snprintf(text, sizeof(text), "0x%x", rc); say("refused", text); return rc; }
    sleep(5);   // the call returns before the system is down; the clock of this wait stands still while it sleeps
    say("awake again", "");
    return rc;
}

int main(int argc, char **argv) {
    uint32_t grace = 10, again = 30, state = 0;
    int ac = 0, dry = 0, c;
    while ((c = getopt(argc, argv, "g:r:an")) != -1) {
        if (c == 'g') grace = (uint32_t)atoi(optarg);
        else if (c == 'r') again = (uint32_t)atoi(optarg);
        else if (c == 'a') ac = 1;
        else if (c == 'n') dry = 1;
        else return 2;
    }
    if (grace < 3 || grace > 3600) grace = 10;
    if (again < 5 || again > 3600) again = 30;
    if (screenWait(~0u, 1, &state) != 0) { perror("kern.opd2515.screen_wait"); sleep(60); return 1; }
    io_connect_t pm = IOPMFindPowerManagement(MACH_PORT_NULL);
    if (!pm) { fprintf(stderr, "no power management\n"); return 1; }
    IONotificationPortRef port = NULL;
    io_object_t note = IO_OBJECT_NULL;
    if (!dry) gRoot = IORegisterForSystemPower(NULL, &port, onPower, &note);
    if (gRoot) IONotificationPortSetDispatchQueue(port, dispatch_queue_create("org.unixnu.opd-sleepd.power", NULL));
    if (gRoot) {
        signal(SIGTERM, SIG_IGN);   // comes to onEnd() instead
        dispatch_source_t end = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
        dispatch_source_set_event_handler_f(end, onEnd);
        dispatch_resume(end);
    }
    say("started", dry ? "dry run" : "");
    const double litFor = driverSeconds(" lastWakeAge=");   // started anew on a tablet in use: the screen has been lit for longer than this program runs
    if (!(state & 1u) && litFor > 0 && litFor < upSeconds()) gLitAt = upSeconds() - litFor;
    for (;;) {
        const uint32_t was = state;
        if (!(state & 1u)) {   // lit: nothing to do until that changes, unless a date has lit it and nobody comes
            char who[224];
            static unsigned long counted;
            if (gLitAt == 0) gLitAt = upSeconds(), gComing = 0;
            gDarkSince = INT64_MAX;
            int left = leftAlone(), gone = 0;
            if (left == 0) {   // on the charger as well: it slept before
                left = (int)again;
                if (busy(1, who, sizeof(who))) say("stays awake", who);
                else if (torchOn()) say("stays awake", "the torch is on");
                else if (dry) say("would sleep", "nobody came");   // with a USB device as well: it was there when the user sent the tablet to sleep
                else {
                    freeAudio();
                    if (leftAlone() == 0) {
                        const unsigned long sleep = sleepEndedByDate();
                        if (sleep != counted) ++gAlone;
                        counted = sleep;
                        gDarkSince = (int64_t)time(NULL);   // a date that passes from here on has not been seen
                        gone = goToSleep(pm, "sleep, nobody came") == kIOReturnSuccess;
                        if (!gone) gDarkSince = INT64_MAX;
                    }
                }
            }
            if (screenWait(was, left < 0 ? 0 : (uint32_t)left * 1000u, &state) != 0 && errno != EINTR) { perror("screen_wait"); return 1; }
            if (state != was && !gone) somebodyCame();   // by hand
            if (state != was) gLitAt = 0;
            continue;
        }
        if (gDarkSince == INT64_MAX) {   // said here already: one that passes before the sleep is made up for then
            char who[256];
            gDarkSince = (int64_t)time(NULL);
            if (!dry && wakeSayAnew(toldDate(), gDarkSince)) (void)tellDate(who, sizeof(who));
        }
        for (uint32_t wait = grace; state == was;) {
            if (screenWait(was, wait * 1000u, &state) != 0 && errno != EINTR) { perror("screen_wait"); return 1; }
            if (state != was) break;
            char who[224];
            wait = again;
            if (!kernelReady()) { say("stays awake", "the kernel has no deep sleep (kern.opd2515.sleep_status)"); continue; }
            if (!ac && !onBattery()) { say("stays awake", "external power"); continue; }
            if (busy(0, who, sizeof(who))) { say("stays awake", who); continue; }
            if (torchOn()) { say("stays awake", "the torch is on"); continue; }
            if (usbDevice()) { say("stays awake", "a USB device is connected"); continue; }
            if (dry) { say("would sleep", ""); continue; }
            freeAudio();
            if (screenWait(was, 1, &state) == 0 && state != was) break;   // switched on in the last two seconds
            if (goToSleep(pm, "sleep") == kIOReturnSuccess) wait = grace;
        }
    }
}
