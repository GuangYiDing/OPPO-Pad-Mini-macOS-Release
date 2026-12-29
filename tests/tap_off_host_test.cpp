// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of tools/tablet/OPDTouchControl/OPDTapOff.h: fingers on a made-up macOS screen, and what may switch it off.
// The times are Android's public ones (ViewConfiguration: DOUBLE_TAP_MIN_TIME 40, DOUBLE_TAP_TIMEOUT 300 ms), the window levels those of
// CGWindowLevel.h, both written down here and not taken from the header.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <vector>

#include "../tools/tablet/OPDTouchControl/OPDTapOff.h"

namespace {

const int kMenuBar = 24, kMenu = 101;
const double kW = 1504, kH = 1000;

// One finger: down for "held" seconds, moving by "slip"; returns whether that ended a double tap.
struct Finger {
    OpdTapOff t = {};
    double now = 100;
    int looks = 0;                          // how often the windows are asked for
    void down(double x, double y) { opdTapDown(&t, now, x, y); }
    int several = 0;
    bool up(double x, double y) { return opdTapUp(&t, now, x, y, several) != 0 && ++looks; }
    bool tap(double x, double y, double held = 0.06, double slip = 0) {
        down(x, y);
        now += held;
        return up(x + slip, y);
    }
};

bool twice(double held1, double gap, double held2, double apart = 0, double slip1 = 0, double slip2 = 0) {
    Finger f;
    assert(!f.tap(700, 10, held1, slip1));
    f.now += gap;
    return f.tap(700 + apart, 10, held2, slip2);
}

void taps() {
    assert(twice(0.06, 0.12, 0.06));
    assert(twice(0.24, 0.29, 0.24));
    // the pause between the taps
    assert(!twice(0.06, 0.030, 0.06) && twice(0.06, 0.045, 0.06));
    assert(twice(0.06, 0.295, 0.06) && !twice(0.06, 0.310, 0.06));
    // held too long: selecting or dragging, first or second
    assert(!twice(0.30, 0.12, 0.06) && !twice(0.06, 0.12, 0.30));
    // moved: a swipe
    assert(!twice(0.06, 0.12, 0.06, 0, 20) && !twice(0.06, 0.12, 0.06, 0, 0, 20) && twice(0.06, 0.12, 0.06, 0, 8, 8));
    // a second finger came meanwhile: with the first tap or with the second
    for (int which = 0; which < 3; ++which) {
        Finger f;
        f.several = which == 1;
        assert(!f.tap(700, 10));
        f.now += 0.12;
        f.several = which == 2;
        assert(f.tap(700, 10) == (which == 0));
    }
    // two different places
    assert(twice(0.06, 0.12, 0.06, 30) && !twice(0.06, 0.12, 0.06, 60) && !twice(0.06, 0.12, 0.06, -60));

    // One tap is nothing. Three are one double tap; a fourth makes the next one.
    Finger f;
    assert(!f.tap(5, 5) && f.looks == 0);
    f.now += 0.1;
    assert(f.tap(5, 5) && f.looks == 1);
    f.now += 0.1;
    assert(!f.tap(5, 5) && f.looks == 1);
    f.now += 0.1;
    assert(f.tap(5, 5) && f.looks == 2);

    // Below any menu bar nobody is asked, not even for a double tap. The usual one is 24 to 40 points high.
    for (double y : { 0.0, 24.0, 40.0, 59.0, 61.0, 500.0, 999.0 }) {
        Finger h;
        assert(!h.tap(700, y) && h.looks == 0);
        h.now += 0.1;
        assert(h.tap(700, y) == (y < 60) && h.looks == (y < 60));
    }

    // Slow taps: each begins a new pair, and only the last two count.
    Finger s;
    assert(!s.tap(5, 5));
    s.now += 1;
    assert(!s.tap(5, 5) && s.looks == 0);
    s.now += 0.1;
    assert(s.tap(5, 5) && s.looks == 1);

    // A long press between two taps breaks them apart.
    Finger l;
    assert(!l.tap(5, 5));
    l.now += 0.1;
    assert(!l.tap(5, 5, 0.6));
    l.now += 0.1;
    assert(!l.tap(5, 5));

    // Two fingers that land together: only "all up" arrives. Neither that nor a tap around it is a double tap.
    Finger m;
    assert(!m.up(5, 5));
    m.now += 0.1;
    assert(!m.up(5, 5));
    m.now += 0.1;
    assert(!m.tap(5, 5));
    m.now += 0.1;
    assert(!m.up(5, 5));
    m.now += 0.1;
    assert(!m.tap(5, 5));

    // An "up" that got lost.
    Finger g;
    assert(!g.tap(5, 5));
    g.now += 0.1;
    g.down(5, 5);
    g.now += 0.1;
    assert(!g.tap(5, 5));

    // A clock that goes back, or a place that is no number.
    Finger b;
    assert(!b.tap(5, 5));
    b.now -= 50;
    assert(!b.tap(5, 5));
    b.now += 0.1;
    b.down(5, 5);
    b.now -= 0.01;
    assert(!b.up(5, 5));
    Finger n;
    assert(!n.tap(5, 5));
    n.now += 0.1;
    n.down(5, 5);
    n.now += 0.05;
    assert(!n.up(NAN, 5));
}

// The screen of a Mac: menu bar with symbols, two app windows, the Dock, a widget, Finder's desktop, the wallpaper.
struct Screen {
    std::vector<OpdTapWindow> all = {
        { 25, 1300, 0, 60, 33 },            // a symbol of the control centre
        { 25, 1360, 0, 140, 33 },           // clock
        { 24, 0, 0, kW, 33 },               // menu bar
        { 20, 300, 920, 900, 80 },          // Dock
        { 0, 100, 100, 600, 500 },          // in front
        { 0, 400, 300, 700, 500 },          // behind it
        { -2147483601, 1200, 60, 160, 160 },   // widget
        { -2147483603, 0, 0, kW, kH },      // Finder
        { -2147483623, 0, 0, kW, kH },      // wallpaper
    };
    bool bar(double x, double y) const { return opdTapOnMenuBar(all.data(), (int)all.size(), kMenuBar, kMenu, x, y) != 0; }
};

void windows() {
    const Screen s;
    assert(s.bar(700, 10) && s.bar(0, 0) && s.bar(1299, 32));
    assert(!s.bar(1310, 10) && !s.bar(1400, 10) && !s.bar(1360, 10));             // symbols, the clock
    assert(!s.bar(700, 33) && !s.bar(50, 700) && !s.bar(150, 150) && !s.bar(500, 950) && !s.bar(1250, 100));
    assert(!s.bar(-1, 10) && !s.bar(kW, 10) && !s.bar(700, -1) && !s.bar(NAN, 10));

    // An open menu, wherever it is in the list and on the screen.
    for (size_t i = 0; i <= s.all.size(); ++i) {
        Screen o = s;
        o.all.insert(o.all.begin() + (long)i, OpdTapWindow{ kMenu, 40, 33, 200, 300 });
        assert(!o.bar(700, 10));
    }
    // Something that lies over everything: the lock screen, the picture of a rotation, the keyboard.
    for (int level : { 1000, 2000, 1500, 25, 21, 3 }) {
        Screen o = s;
        o.all.insert(o.all.begin(), OpdTapWindow{ level, 0, 0, kW, kH });
        assert(!o.bar(700, 10));
    }
    // An app on the full screen: there is no menu bar.
    Screen f = s;
    f.all.erase(f.all.begin(), f.all.begin() + 4);
    f.all.insert(f.all.begin(), OpdTapWindow{ 0, 0, 0, kW, kH });
    assert(!f.bar(700, 10));
    assert(!opdTapOnMenuBar(nullptr, 0, kMenuBar, kMenu, 1, 1));
}

void elements() {
    assert(opdTapElement("AXMenuBar"));
    for (const char *role : { "AXMenuBarItem", "AXMenu", "AXMenuItem", "AXButton", "AXWindow", "AXGroup", "AXApplication", "" }) assert(!opdTapElement(role));
    assert(!opdTapElement(nullptr));
}

}  // namespace

int main() {
    taps();
    windows();
    elements();
    std::puts("tap_off_host_test: ALL PASSED");
}
