// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDTapOff.h: "a double tap on the menu bar turns the screen off": were these two taps, and does nothing else take them there?
//
// Only an empty place of the menu bar counts. The list of windows and the accessibility element under the finger must both say so: a menu, a symbol
// or a window that nobody thought of makes them disagree, and then nothing happens.
// Kept free of macOS for tests/tap_off_host_test.cpp; OPDTapOffView.swift does the looking.
#pragma once
#include <math.h>
#include <string.h>

// Android's public limits (ViewConfiguration): the second tap begins 40 to 300 ms after the first. How long and how far a finger may stay down and
// move, and how far apart the taps may be, is chosen here: less than Android allows.
#define OPD_TAP_GAP_MIN 0.040   // s
#define OPD_TAP_GAP_MAX 0.300
#define OPD_TAP_HELD    0.250
#define OPD_TAP_MOVED   12.0    // points
#define OPD_TAP_APART   40.0
#define OPD_TAP_LOWEST  60.0    // points from the top: no menu bar is that high, so nobody has to be asked about a tap below it

typedef struct { int taps, down; double at, x, y; } OpdTapOff;   // taps: complete ones; at: the last edge; x, y: where the last tap began

static inline int opdTapFar(const OpdTapOff *t, double x, double y, double most) { return !(hypot(x - t->x, y - t->y) <= most); }

// A finger is down where none was.
static inline void opdTapDown(OpdTapOff *t, double at, double x, double y) {
    const double gap = at - t->at;
    const int second = t->taps == 1 && !t->down && gap >= OPD_TAP_GAP_MIN && gap <= OPD_TAP_GAP_MAX && !opdTapFar(t, x, y, OPD_TAP_APART);
    t->taps = second;
    t->down = 1;
    t->at = at;
    t->x = x;
    t->y = y;
}

// No finger is down any more; x, y: where the last one was. several: there was more than one meanwhile, that is no tap. True: a
// double tap, high enough to look at what is there. Only then: the list of windows is long.
static inline int opdTapUp(OpdTapOff *t, double at, double x, double y, int several) {
    const int tap = t->down && !several && at >= t->at && at - t->at <= OPD_TAP_HELD && !opdTapFar(t, x, y, OPD_TAP_MOVED);
    t->taps = tap ? t->taps + 1 : 0;
    t->down = 0;
    t->at = at;
    return t->taps == 2 && y <= OPD_TAP_LOWEST;   // the next one down begins anew
}

// One window on the screen; its frame counts from the top left.
typedef struct { int level; double x, y, w, h; } OpdTapWindow;

static inline int opdTapInside(OpdTapWindow w, double x, double y) { return x >= w.x && y >= w.y && x < w.x + w.w && y < w.y + w.h; }

// Is the menu bar the first window at this place? all: frontmost first; menuBar, menu: the levels as CGWindowLevelForKey() says them. An open menu
// anywhere takes every tap: that closes it.
static inline int opdTapOnMenuBar(const OpdTapWindow *all, int count, int menuBar, int menu, double x, double y) {
    int found = 0, bar = 0;
    for (int i = 0; i < count; ++i) {
        if (all[i].level == menu) return 0;
        if (found || !opdTapInside(all[i], x, y)) continue;
        found = 1;
        bar = all[i].level == menuBar;
    }
    return bar;
}

// The accessibility element under the finger. A title or a symbol is an element of its own, the bar itself is not one of them.
// NULL: no answer, or the element does not say what it is.
static inline int opdTapElement(const char *role) { return role && strcmp(role, "AXMenuBar") == 0; }
