// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: a decoder session closed with pictures inside gives every one of them back before the close is answered (qcom_iris/kernel/VtHost.cpp, the driver's own source, over tests/host_shims/vt_host).
#include "VtModel.h"
#include <tuple>

extern "C" {
extern volatile uint32_t vt_host_unknown;
extern volatile uint32_t vt_host_last_unknown;
}

namespace {
// A program that closes its session with pictures still in the device (the tablet, 2026-12-25: VTDecompressionSessionInvalidate never came
// back): they are handed over as dropped, once each.
void closesWithPicturesInside() {
    for (const bool coming : {false, true}) {
        gHolds = !coming;
        Guest g;
        g.layers = 1;
        assert(!g.start(1, 7680, 4320));
        for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
        assert(g.answered(g.send(1, cc("dinv"), {}), 0));
        assert(g.handed(0, 12, 0) && closed(0));
        g.send(1, cc("-dec"), {});
        assert(g.handed(0, 12, 0));
    }
    gHolds = false;
}

// The same, and the program's thread for the decoder's messages comes to them late: after the answer to the close it takes no picture any
// more, and VTDecompressionSessionInvalidate waited for the rest for ever (the tablet, 2026-12-26). So that answer is the last thing.
void closesBeforeThePicturesAreTaken() {
    gHolds = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
    g.busy = true;
    const uint64_t r = g.send(1, cc("dinv"), {});
    assert(!g.answered(r, 0));
    g.work();
    assert(g.handed(0, 12, 0) && g.answered(r, 0));
    g.send(1, cc("-dec"), {});
    gHolds = false;
    assert(!g.start(2, 1920, 1080) && g.answered(g.send(2, cc("dinv"), {}), 0));   // nothing inside: at once
}

// The same with one synchronous frame, whose Demt the worker waits for when the close comes and cuts that short.
void closesDuringASynchronousFrame() {
    Guest g;
    assert(!g.start(1, 1920, 1080));
    g.busy = true;
    const uint64_t f = g.give(1, 0, 0, true, false);
    assert(g.waiting(1));
    const uint64_t r = g.send(1, cc("dinv"), {});
    assert(!g.answered(r, 0) && g.soon(f, -12903));
    g.work();
    assert(g.handed(0, 1, 0) && g.answered(r, 0));
    g.send(1, cc("-dec"), {});
}

// The same when the last picture is one of a layer that is given up while it waits for the device.
void closesAfterALayerLeftOut() {
    gDisplayOrder = gKeepsInputs = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 32 + 4; ++n) g.give(1, n, n, !n);   // four are in the device, 32 wait: behind
    for (; Guest::layer(n) != 4; ++n) g.give(1, n, n, false);
    g.busyFrom = n;
    g.busy = true;
    ahead(500);   // the next layer may go
    g.give(1, n, n, false);
    sendInputs();
    assert(g.handed(0, n, 0) && g.waiting(1));
    const uint64_t r = g.send(1, cc("dinv"), {});
    assert(!g.answered(r, 0));
    g.work();
    assert(g.handed(n, n + 1, 0) && g.answered(r, 0));
    g.send(1, cc("-dec"), {});
    gDisplayOrder = false;
}

// A program that never takes its pictures: the close is answered after two seconds all the same, once. One that lets the session go while the
// close waits hears the answer then, and nothing looks at the session after that.
void closesAndNeverTakesThePictures() {
    gHolds = true;
    {
        Guest g;
        assert(!g.start(1, 1920, 1080));
        for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
        g.busy = true;
        const uint64_t r = g.send(1, cc("dinv"), {});
        ahead(1500);
        usleep(20000);
        assert(!g.answered(r, 0));
        ahead(500);
        assert(g.soon(r, 0));
        g.work();   // too late, and harmless
        g.send(1, cc("-dec"), {});
    }
    for (const bool all : {false, true}) {   // the session alone, or the whole program
        Guest g;
        assert(!g.start(1, 1920, 1080));
        for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
        g.busy = true;
        const uint64_t r = g.send(1, cc("dinv"), {});
        assert(!g.answered(r, 0));
        if (all) continue;
        g.send(1, cc("-dec"), {});
        assert(g.answered(r, 0));
        ahead(2000);
        usleep(20000);
    }
    ahead(2000);
    usleep(20000);
    gHolds = false;
}

// Two closes of one session, before its pictures are taken: each is answered.
void closesTwice() {
    gHolds = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
    g.busy = true;
    const uint64_t first = g.send(1, cc("dinv"), {}), second = g.send(1, cc("dinv"), {});
    assert(!g.answered(first, 0) && !g.answered(second, 0));
    g.work();
    assert(g.handed(0, 12, 0) && g.answered(first, 0) && g.answered(second, 0));
    g.send(1, cc("-dec"), {});
    gHolds = false;
}

// A second close while the answer to the first one, two seconds late, is still on its way: the session that goes then waits for that.
void closesAgainAfterTwoSeconds() {
    gHolds = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
    g.busy = g.stalls = true;
    const uint64_t first = g.send(1, cc("dinv"), {});
    ahead(2000);
    while (!g.stalled) usleep(1000);
    const uint64_t second = g.send(1, cc("dinv"), {});
    std::thread across([&g] { usleep(50000); g.stalls = false; });
    g.send(1, cc("-dec"), {});
    across.join();
    assert(g.answered(first, 0) && g.answered(second, 0));
    gHolds = false;
}

// A dfin that comes while the device session is let go after the one before it, or once it is gone.
void finishesTwice() {
    for (unsigned us = 0; us <= 40000; us += 2000) {
        Guest g;
        assert(!g.start(1, 3840, 2160));
        for (int64_t n = 0; n < 4; ++n) g.give(1, n, n, !n);
        assert(g.soon(g.send(1, cc("dfin"), {}), 0) && g.handed(0, 4, 0));
        usleep(us);
        assert(g.soon(g.send(1, cc("dfin"), {}), 0));
    }
}

// A dfin of a film the device has no buffers for its pictures for: it refuses the drain. Asked again without a pause, the worker kept a core
// busy till the two seconds of the dfin were over (the tablet, 2026-12-28: 290063 times after a few such films).
void finishesBeforeTheSizeIsKnown() {
    gSizeUnknown = true;
    Guest g;
    assert(!g.start(1, 3840, 2160));
    for (int64_t n = 0; n < 4; ++n) g.give(1, n, n, !n);
    const unsigned before = stops();
    const uint64_t r = g.send(1, cc("dfin"), {});
    ahead(200);   // FinishDrainMs
    usleep(300000);
    assert(!g.answered(r, 0));
    const unsigned asked = stops() - before;
    if (!asked || asked > 10) fprintf(stderr, "asked for the drain %u times in half a second\n", asked);
    assert(asked && asked <= 10);
    ahead(2000);
    assert(g.soon(r, 0) && g.handed(0, 4, 0));   // and the two seconds end it as before
    g.end(1);
    gSizeUnknown = false;
}

// A dfin of a film whose pictures' queue takes long to start (8K on the tablet: about a second to the first picture). No picture could come so far, so it is
// not drained at once: the film goes on without a key picture afterwards, and what a drain takes from the decoder is missing from then on.
void finishesWhileTheQueueStarts() {
    gHolds = true;
    gQueueTakes = 900;
    Guest g;
    assert(!g.start(1, 3840, 2160));
    for (int64_t n = 0; n < 3; ++n) g.give(1, n, n, !n);
    const unsigned before = stops();
    const uint64_t r = g.send(1, cc("dfin"), {});
    usleep(100000);
    if (stops() != before) fprintf(stderr, "drained before a picture could come\n");
    assert(stops() == before && !g.answered(r, 0));
    ahead(200);   // FinishDrainMs: nothing came by itself, now it is asked for
    usleep(100000);
    assert(stops() == before + 1);
    ahead(2000);
    assert(g.soon(r, 0));
    g.end(1);
    gQueueTakes = 0;
    gHolds = false;
}

// HEIF/HEIC tiled decode probes (`dsts`, `dtfi`, `dtil`) reply -12900 (kVTPropertyNotSupportedErr)
// when FlagRequest is set and stay silent otherwise, without incrementing vt_host_unknown or
// overwriting vt_host_last_unknown, while genuine unknown messages still bump vt_host_unknown.
void tileProbesReturnUnsupportedWithoutUnknownBump() {
    struct ProbeGuest {
        void *host = nullptr;
        uint64_t req = 0;
        std::vector<std::tuple<uint32_t, uint64_t, int32_t>> replies;
        ProbeGuest() : host(vt_host_client_open(this, take, nullptr, 1)) { assert(host); }
        ~ProbeGuest() { vt_host_client_close(host); }
        static bool take(void *self, const uint8_t *m, uint32_t n) {
            auto &g = *static_cast<ProbeGuest *>(self);
            Header h;
            int32_t err = 0;
            assert(header(m, n, h));
            assert(paramS32(m, n, cc(",err"), err));
            g.replies.emplace_back(h.type, h.request, err);
            return true;
        }
        uint64_t sendRaw(uint32_t type, uint32_t flags) {
            uint8_t uuid[16] = {1}, head[HeaderBytes];
            Writer w(head, sizeof head);
            w.header(type, flags, uuid, ++req);
            vt_host_message(host, head, w.size(), nullptr, 0);
            return req;
        }
    };

    ProbeGuest pg;
    const uint32_t prevUnknown = vt_host_unknown;
    const uint32_t prevLast = vt_host_last_unknown;
    for (const uint32_t code : { cc("dsts"), cc("dtfi"), cc("dtil") }) {
        const size_t beforeReplies = pg.replies.size();
        const uint64_t r = pg.sendRaw(code, FlagRequest);
        assert(pg.replies.size() == beforeReplies + 1u);
        assert(std::get<0>(pg.replies.back()) == code);
        assert(std::get<1>(pg.replies.back()) == r);
        assert(std::get<2>(pg.replies.back()) == -12900);
        // Non-request message with same FourCC: silent drop, no reply, no unknown bump.
        pg.sendRaw(code, 0u);
        assert(pg.replies.size() == beforeReplies + 1u);
    }
    assert(vt_host_unknown == prevUnknown);
    assert(vt_host_last_unknown == prevLast);

    // Genuine unknown request still increments vt_host_unknown and records vt_host_last_unknown.
    const uint64_t rUnk = pg.sendRaw(cc("zzzz"), FlagRequest);
    assert(vt_host_unknown == prevUnknown + 1u);
    assert(vt_host_last_unknown == cc("zzzz"));
    assert(std::get<0>(pg.replies.back()) == cc("zzzz"));
    assert(std::get<1>(pg.replies.back()) == rUnk);
    assert(std::get<2>(pg.replies.back()) == -12900);
}
}

int main() {
    closesWithPicturesInside();
    closesBeforeThePicturesAreTaken();
    closesDuringASynchronousFrame();
    closesAfterALayerLeftOut();
    closesAndNeverTakesThePictures();
    closesTwice();
    closesAgainAfterTwoSeconds();
    finishesTwice();
    finishesBeforeTheSizeIsKnown();
    finishesWhileTheQueueStarts();
    tileProbesReturnUnsupportedWithoutUnknownBump();
    printf("PASS: vt_host_close_host_test (a close with pictures inside, before they are taken, during a synchronous frame, twice; two finishes in a row; HEIF tile probes)\n");
}
