// SPDX-License-Identifier: BSD-2-Clause-Patent
// sleep-holders.h: how long a program may keep the tablet awake behind a dark screen (opd-sleepd.c, tests/sleep_holders_host_test.cpp).
//
// Some programs ask macOS not to sleep as long as they run, not only while they have something to do: remote desktops, phone links. A Mac does not
// notice, it sleeps when its lid is closed whoever asks. This tablet has no lid, so one such program empties the battery in a night.
// On the battery a program therefore gets some minutes of dark screen. After that its wish counts no more, until the program has let go of it.
// What takes longer stands still in the sleep and goes on after it; a connection to another computer may break. `caffeinate` or a charger keeps the
// tablet awake for such a job. No macOS headers here, and no clock: the caller says how many seconds the tablet has been awake (they stand still in a sleep).
#pragma once
#include <stdint.h>
#include <string.h>

enum { kHolderMinutes = 10, kHoldersMax = 64 };
struct SleepHolder { int pid; double held; uint32_t look; };   // held: seconds with a dark screen; look: when it was met last, 0 = free
struct SleepHolders { struct SleepHolder one[kHoldersMax]; uint32_t look; double at, add; };   // all zero at first

// Sound that plays, and what the user has switched on for just this, may take all night.
static inline int holderNoLimit(const char *proc) {
    return strcmp(proc, "coreaudiod") == 0 || strcmp(proc, "caffeinate") == 0 || strcmp(proc, "opd-hotspot") == 0;
}

// A look at all programs begins. now: seconds awake; since: what `now` was when their time began to count, with the screen dark and no charger.
static inline void holdersLook(struct SleepHolders *s, double now, double since) {
    const double from = s->at > since ? s->at : since;
    s->add = now > from ? now - from : 0;
    s->at = now;
    if (++s->look == 0) s->look = 1;
}

// This program asks the tablet to stay awake, once or several times. Does that count? limit: in seconds, 0 = always.
static inline int holderCounts(struct SleepHolders *s, int pid, double limit) {
    struct SleepHolder *mine = NULL, *spare = NULL;
    for (int i = 0; i < kHoldersMax; ++i) {
        struct SleepHolder *one = &s->one[i];
        if (one->look != 0 && one->pid == pid) mine = one;
        if (one->look == 0 && !spare) spare = one;
    }
    if (!mine && limit > 0 && spare) {   // from now on
        mine = spare;
        mine->pid = pid;
        mine->held = 0;
    } else if (mine && mine->look != s->look) {
        mine->held += s->add;
    }
    if (mine) mine->look = s->look;
    return limit <= 0 || (mine && mine->held < limit);   // no room, more than any tablet runs: rather a sleep too early than none
}

// The look is over: who was not met in it has let go, and may ask anew.
static inline void holdersLooked(struct SleepHolders *s) {
    for (int i = 0; i < kHoldersMax; ++i) if (s->one[i].look != s->look) s->one[i].look = 0;
}

// Is there anybody whose minutes run? Then somebody has to look now and then whether he has let go, also while the screen is lit.
static inline int holdersAny(const struct SleepHolders *s) {
    for (int i = 0; i < kHoldersMax; ++i) if (s->one[i].look != 0) return 1;
    return 0;
}
