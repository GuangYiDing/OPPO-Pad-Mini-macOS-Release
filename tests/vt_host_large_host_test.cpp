// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: films above 4096x2304 on the decoder device: which of them it gets, and that one it cannot take or cannot play ends with an error and not
// with a black or standing picture (qcom_iris/kernel/VtHost.cpp, the driver's own source, over tests/host_shims/vt_host).
#include "VtModel.h"
#include "VtRoom.h"

namespace {
enum : uint32_t { Streamon = 18, Streamoff = 19 };
enum : int { Ebusy = 16 };
// kVTAllocationFailedErr: what a start of such a size has always been answered with on this tablet, and VideoToolbox took its own decoder.
constexpr int32_t AsBefore = -12904, Malfunction = -12911;   // kVTVideoDecoderMalfunctionErr

unsigned gRefusals;   // so many calls for the format are answered with gRefusal
int gRefusal;
int refuses(uint32_t, uint32_t code, const uint32_t *) { return code == SFmt && gRefusals && gRefusals-- ? gRefusal : -1; }
bool gNoMemory;   // none for the pictures
int hasNoMemory(uint32_t session, uint32_t code, const uint32_t *w) {
    const uint32_t change = 5;
    if (code == Streamoff) tell(2, session, &change, 4);   // the last it says of the stream comes as the session is closed: not of the next one
    return gNoMemory && code == Streamon && w[0] == Capture ? Enomem : -1;
}
std::atomic<bool> gPlays{false};   // the queue for the pictures is started
int tellsWhenItPlays(uint32_t, uint32_t code, const uint32_t *w) { if (code == Streamon && w[0] == Capture) gPlays = true; return -1; }

int hasNoMemoryAtAll(uint32_t, uint32_t code, const uint32_t *w) { return code == Streamon && w[0] == Output ? Enomem : -1; }
int hasNoMemoryOnce(uint32_t, uint32_t code, const uint32_t *w) { return code == Streamon && w[0] == Output && gRefusals && gRefusals-- ? Enomem : -1; }

// The device fails the only session.
void fail() {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    tell(0, gOpen.begin()->first, nullptr, 0);
}

// The device's room (IrisMedia.cpp, largePicture; tested in iris_media_host_test): films above 4096x2304 within one picture of 8192x4352 together.
int roomForOne(uint32_t session, uint32_t code, const uint32_t *w) {
    const auto blocks = [](uint32_t width, uint32_t height) { const uint32_t n = (width + 15) / 16 * ((height + 15) / 16); return n > 36864 ? n : 0; };
    if (code != SFmt || !blocks(w[2], w[3])) return -1;
    uint32_t all = blocks(w[2], w[3]);
    for (const auto &o : gOpen) if (o.first != session) all += blocks(o.second.width, o.second.height);
    return all > 139264 ? Ebusy : -1;
}

// Whether each frame of [from, to) comes back within two seconds, once, with `error`.
bool allWith(Guest &g, int64_t from, int64_t to, int32_t error) {
    for (unsigned ms = 0; ms < 2000; ++ms, usleep(1000)) {
        std::lock_guard<std::mutex> l(g.lock);
        int64_t n = from;
        while (n < to && g.handedOver[n] == std::vector<int32_t>{error}) ++n;
        if (n == to) return true;
    }
    return false;
}

// A start refused is what makes VideoToolbox decode in software.
void whoGetsTheDevice() {
    Guest g;
    gOpenings = 0;
    // macOS's moving wallpapers, in five layers, stay with macOS's own decoder; those up to 4096x2304 with the device.
    assert(g.start(1, 4480, 3088) == AsBefore && !gOpenings);
    assert(!g.start(1, 3840, 2160) && openSessions() == 1);
    assert(g.start(1, 4480, 3088) == AsBefore && !openSessions());   // the same session, for another film
    g.end(1);
    g.layers = 1;
    for (const uint32_t codec : {cc("hvc1"), cc("av01")}) {
        assert(!g.start(2, 7680, 4320, codec) && openSessions() == 1);
        g.end(2);
        vt_host_large = 0;   // as before
        assert(g.start(3, 5120, 2880, codec) == AsBefore && g.start(3, 4096, 2320, codec) == AsBefore && !openSessions());
        assert(!g.start(3, 4096, 2304, codec));
        g.end(3);
        vt_host_large = 1;
    }
}

// Another film has the room: refused, and nothing stays open. The session closed just before the start gives its room back a little later.
void waitsForRoom() {
    Guest g;
    g.layers = 1;
    gInstead = refuses;
    gRefusal = Ebusy;
    gRefusals = 3;
    assert(!g.start(1, 7680, 4320) && !gRefusals && openSessions() == 1);
    g.end(1);
    gRefusals = 1000;
    assert(g.start(2, 7680, 4320) == AsBefore && gRefusals && !openSessions());
    gRefusals = 1000;   // a smaller picture is not asked for again
    assert(g.start(3, 1920, 1080) == Malfunction && gRefusals == 999 && !openSessions());
    gRefusal = Einval;   // the device never takes it: said at once
    gRefusals = 1000;
    assert(g.start(4, 7680, 4320) == AsBefore && gRefusals == 999 && !openSessions());
    gInstead = nullptr;
}

// The device has no memory for it: the film that plays stays. A smaller one takes its place then, as before.
void takesNoOnesPlace() {
    Guest g;
    g.layers = 1;
    assert(!g.start(1, 3840, 2160));
    gInstead = hasNoMemoryAtAll;
    assert(g.start(2, 7680, 4320) == AsBefore && openSessions() == 1);
    assert(g.start(3, 3840, 2160) == Malfunction && closed(0));
    gInstead = nullptr;
    // Also with so many open that none has room to spare.
    for (uint8_t i = 4; i < 10; ++i) assert(!g.start(i, 640, 360));
    gInstead = hasNoMemoryOnce;
    gRefusals = 1;
    assert(!g.start(10, 640, 360) && !gRefusals && closed(6));
    gInstead = nullptr;
}

// It starts beside one film of 4K or two of 1920x1080, not beside one of each or two of 4K that play: in software then, and none of them loses its place for it. One idle for long does.
void startsBesideOthers() {
    Guest g;
    g.layers = 1;
    gInstead = roomForOne;
    assert(!g.start(1, 1920, 1080) && !g.start(2, 1920, 1080) && !g.start(9, 7680, 4320) && openSessions() == 3);
    for (const uint8_t id : {1, 2, 9}) g.end(id);
    assert(closed(0));
    assert(!g.start(1, 3840, 2160) && !g.start(9, 7680, 4320) && openSessions() == 2);
    g.end(9);
    assert(closed(1) && !g.start(2, 1920, 1080));
    assert(g.start(9, 7680, 4320) == AsBefore && openSessions() == 2);
    g.end(2);
    assert(closed(1) && !g.start(2, 3840, 2160));
    assert(g.start(9, 7680, 4320) == AsBefore && openSessions() == 2);
    assert(!g.start(3, 3840, 2160));   // with three no place at all is left (deviceRoom)
    assert(g.start(9, 7680, 4320) == AsBefore && openSessions() == 3);
    g.end(3);
    assert(closed(2));
    ahead(60000);
    g.give(2, 0, 0, true);
    assert(allWith(g, 0, 1, 0));
    assert(!g.start(9, 7680, 4320) && closed(2));
    assert(!g.start(4, 1920, 1080));
    assert(g.start(8, 5120, 2880) == AsBefore && openSessions() == 3);   // nor beside another large one
    gInstead = nullptr;
}

// Films opened beside it meanwhile do not end it at a seek, which starts it again; and they play on. Nor does the switch, turned off meanwhile:
// it is for the next film.
void seeksBesideOthers() {
    Guest g, others;
    g.layers = others.layers = 1;
    gInstead = roomForOne;
    assert(!g.start(1, 7680, 4320));
    for (int64_t n = 0; n < 4; ++n) g.give(1, n, n, !n);
    assert(allWith(g, 0, 4, 0) && !others.start(8, 3840, 2160) && !others.start(9, 3840, 2160));
    vt_host_large = 0;
    for (int64_t to = 8; to < 24; to += 8) {
        gOpenings = 0;
        assert(g.soon(g.send(1, cc("dfin"), {}), 0));
        for (int64_t n = to; n < to + 4; ++n) g.give(1, n, to * 1000 + n, n == to);
        assert(allWith(g, to, to + 4, 0) && gOpenings == 1 && openSessions() == 3);
        others.give(8, to, to, true);
        others.give(9, to + 1, to, true);
        assert(allWith(others, to, to + 2, 0) && gOpenings == 1);
    }
    g.end(1);
    others.end(8);
    others.end(9);
    assert(closed(0) && g.start(1, 7680, 4320) == AsBefore && !openSessions());
    vt_host_large = 1;
    gInstead = nullptr;
}

// Three smaller films beside it: each keeps its device session, and so does the large one. They took each other's place at every sync sample.
void smallOnesStay() {
    const struct { uint32_t width, height; } films[2][4] = {{{7680, 4320}, {640, 360}, {640, 360}, {640, 360}}, {{7680, 4320}, {3840, 2160}, {3840, 2160}, {1920, 1080}}};
    gInstead = roomForOne;
    for (const auto &film : films) {
        Guest g[4];
        gOpenings = 0;
        for (uint8_t i = 0; i < 4; ++i) {
            g[i].layers = 1;
            assert(!g[i].start(i + 1, film[i].width, film[i].height));
        }
        for (int64_t n = 0; n < 24; ++n)
            for (uint8_t i = 0; i < 4; ++i) {
                g[i].give(i + 1, n, n, !(n % 4));
                assert(allWith(g[i], n, n + 1, 0));
            }
        assert(gOpenings == 4 && openSessions() == 4);
        for (uint8_t i = 0; i < 4; ++i) g[i].end(i + 1);
        assert(closed(0));
    }
    gInstead = nullptr;
}

// Let go while it paused, and another film has the room when it goes on: the player gets an error, where it got frames without a picture for as
// long as the other one played.
void cannotGoOn() {
    for (const bool large : {true, false}) {
        Guest g;
        g.layers = 1;
        assert(large ? !g.start(1, 7680, 4320) : !g.start(1, 3840, 2160));
        for (int64_t n = 0; n < 4; ++n) g.give(1, n, n, !n);
        assert(g.soon(g.send(1, cc("dfin"), {}), 0) && allWith(g, 0, 4, 0));
        ahead(1000);
        assert(closed(0));
        gInstead = refuses;
        gRefusal = Ebusy;
        gRefusals = 1000;
        const uint64_t again = g.give(1, 4, 4, true);
        assert(allWith(g, 4, 5, large ? Malfunction : 0) && g.answered(again, large ? Malfunction : 0));
        gInstead = nullptr;
        ahead(1000);   // the room is free
        g.give(1, 5, 5, true);
        assert(allWith(g, 5, 6, 0) && openSessions() == 1 && lastFed() == 5);
    }
}

// The device takes the film and gives no picture: no memory for them, or the firmware fails the session.
void givesNoPicture() {
    gHolds = true;
    for (const bool fails : {false, true}) {
        Guest g;
        g.layers = 1;
        gInstead = hasNoMemory;
        gNoMemory = !fails;
        assert(!g.start(1, 7680, 4320));
        g.give(1, 0, 0, true);
        if (fails) fail();
        assert(allWith(g, 0, 1, Malfunction) && closed(0));
        gInstead = nullptr;
        // The next frame tries once more, with the first one before it: the device plays it now.
        gHolds = false;
        g.give(1, 1, 1, false);
        assert(allWith(g, 0, 1, Malfunction) && allWith(g, 1, 2, 0) && openSessions() == 1);
        gHolds = true;
    }
    // A film up to 4096x2304 as before. Failed by the device: its frames dropped, not failed, which would end the lock screen's player for good.
    Guest g;
    g.layers = 1;
    assert(!g.start(1, 1920, 1080));
    g.give(1, 0, 0, true);
    fail();
    assert(allWith(g, 0, 1, 0) && closed(0));
    g.end(1);
    // Without memory: its frames stay out, and the session.
    gInstead = hasNoMemory;
    gNoMemory = true;
    assert(!g.start(2, 1920, 1080));
    g.give(2, 1, 1, true);
    usleep(200000);
    {
        std::lock_guard<std::mutex> l(g.lock);
        assert(g.handedOver[1].empty() && openSessions() == 1);
    }
    gInstead = nullptr;
    gHolds = false;
}

// Let go before its first picture because others need the room: its frame is dropped, not failed, also when an earlier session of it did fail.
void letGoBeforeItsFirstPicture() {
    Guest g;
    g.layers = 1;
    gHolds = true;
    assert(!g.start(1, 7680, 4320));
    g.give(1, 0, 0, true);
    fail();
    assert(allWith(g, 0, 1, Malfunction) && closed(0));
    const size_t before = fed();
    g.give(1, 1, 1, true);
    for (unsigned ms = 0; ms < 2000 && fed() == before; ++ms) usleep(1000);
    ahead(1000);
    assert(!g.start(2, 3840, 2160) && openSessions() == 2 && !g.start(3, 3840, 2160));
    assert(allWith(g, 1, 2, 0) && closed(2));
    gHolds = false;
}

// One that has given pictures starts again at the next frame, as every film does. Without one after that it has failed.
void failsWhilePlaying() {
    Guest g;
    g.layers = 1;
    gHolds = true;
    gInstead = tellsWhenItPlays;
    assert(!g.start(1, 7680, 4320));
    g.give(1, 0, 0, true);
    g.give(1, 1, 1, false);
    for (unsigned ms = 0; ms < 2000 && !gPlays; ++ms) usleep(1000);
    gInstead = nullptr;
    {
        std::lock_guard<std::recursive_mutex> l(gDevice);
        Buffer b = {};
        b.type = Capture;
        b.used = 1;
        const uint32_t session = gOpen.begin()->first;
        tell(1, session, &b, sizeof b);   // the first picture, decoded
        tell(0, session, nullptr, 0);
    }
    assert(allWith(g, 1, 2, 0) && closed(0));
    gPlays = false;
    gInstead = tellsWhenItPlays;
    g.give(1, 2, 2, true);
    g.give(1, 4, 4, false);
    for (unsigned ms = 0; ms < 2000 && !gPlays; ++ms) usleep(1000);
    gInstead = nullptr;
    {
        std::lock_guard<std::recursive_mutex> l(gDevice);
        Buffer b = {};
        b.type = Capture;
        b.sec = 4;
        b.used = 1;
        b.flags = 0x40;   // V4L2_BUF_FLAG_ERROR: one that could not be decoded is none
        tell(1, gOpen.begin()->first, &b, sizeof b);
    }
    fail();
    assert(allWith(g, 2, 3, Malfunction) && closed(0));
    gHolds = false;
    g.give(1, 3, 3, true);
    assert(allWith(g, 3, 4, 0) && openSessions() == 1);
}
}

int main() {
    assert(gLargeAtFirst == 0);   // at 533 MHz
    whoGetsTheDevice();
    waitsForRoom();
    takesNoOnesPlace();
    startsBesideOthers();
    seeksBesideOthers();
    smallOnesStay();
    cannotGoOn();
    givesNoPicture();
    letGoBeforeItsFirstPicture();
    failsWhilePlaying();
    printf("PASS: vt_host_large_host_test (films above 4096x2304: who gets the device, room for one, an error instead of no picture)\n");
}
