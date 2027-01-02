// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Opd2515DuoBarProto.h (same-source Gate C verification).
#include <cstdio>
#include <cstdlib>
#include "../board/opd2515/package/Opd2515DuoBarProto.h"
#include "../board/opd2515/package/Opd2515OrientProto.h"
#include "../board/opd2515/package/Opd2515TouchProto.h"

static int gFailures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        ++gFailures; \
    } \
} while (0)

static void testResetWhileHeld() {
    using namespace opd2515_duo;
    using opd2515_touch::TouchDelivery;
    opd2515_touch::TouchPublisher publisher;
    TouchStream stream;
    DuoBarTouchRing ring = {};
    auto deliver = [&](TouchDelivery delivery, uint32_t contacts, uint32_t cancelMask) {
        if (delivery == TouchDelivery::Idle) return;
        dispatchBarTouch(contacts, cancelMask, delivery == TouchDelivery::CancelOnly, [&](uint32_t count) {
            if (stream.advance(count)) writeTouchRingFrame(&ring, count, nullptr, nullptr, nullptr, 120, 0);
        });
    };

    deliver(publisher.sample(1, 0, 1), 1, 0);
    deliver(publisher.reset(), 0, 0x1f);
    CHECK(ring.writeSeq == 2 && ring.frames[2].contacts[0].reserved, "reset sends only a cancellation");
    deliver(publisher.sample(1, 0, 1), 1, 0);
    CHECK(ring.writeSeq == 2, "held finger cannot press again after reset");
    deliver(publisher.sample(2, 0, 2), 2, 0);
    deliver(publisher.sample(1, 0, 1), 2, 0); // desktop contact inhibits the strip
    CHECK(ring.writeSeq == 2, "multiple fingers and desktop contacts keep the gesture cancelled");
    deliver(publisher.reset(), 0, 0x1f);
    initTouchRing(&ring);
    resumeTouch(stream, ring, 120);
    CHECK(ring.writeSeq == 1 && ring.frames[1].contacts[0].reserved, "new session inherits cancellation");
    deliver(publisher.sample(0, 0, 1), 0, 0);
    CHECK(stream.cancelled, "a tracked finger still being debounced is not a lift");
    deliver(publisher.sample(0, 0, 0), 0, 0);
    CHECK(ring.writeSeq == 2 && ring.frames[2].count == 0 && !stream.down, "first real empty sample re-arms");
    deliver(publisher.sample(1, 0, 1), 1, 0);
    CHECK(ring.writeSeq == 3 && ring.frames[3].count == 1, "fresh tap after reset reaches the new session");
    deliver(publisher.sample(0, 0x1f, 5), 0, 0x1f);
    CHECK(!stream.down && ring.writeSeq == 5, "ordinary sampled slot cancellation still ends the gesture");
    deliver(publisher.reset(), 0, 0x1f);
    deliver(publisher.sample(1, 0, 1), 1, 0);
    CHECK(ring.writeSeq == 6 && ring.frames[6].count == 1, "an idle reset cannot swallow a new press");

    // Regression 1: GT9966 reset while HID sink is disabled (sinkReady=false).
    // Must retain cancelPending across disabled frames, cancel the old press
    // before the first enabled frame, and only re-arm after a true clean zero.
    {
        // 1a. First enabled frame after HID-off reset is a clean zero contact.
        opd2515_touch::TouchPublisher pub;
        TouchStream st;
        DuoBarTouchRing r = {};
        initTouchRing(&r);
        auto push = [&](TouchDelivery d, uint32_t c, uint32_t cm) {
            if (d == TouchDelivery::Idle) return;
            const bool cancelOnly = (d == TouchDelivery::CancelOnly);
            const bool cancelBefore = (d == TouchDelivery::CancelThenSample);
            dispatchBarTouch(c, cm, cancelOnly, [&](uint32_t n) {
                if (st.advance(n)) writeTouchRingFrame(&r, n, nullptr, nullptr, nullptr, 120, 0);
            }, cancelBefore);
        };
        push(pub.sample(1, 0, 1, true), 1, 0);
        CHECK(r.writeSeq == 1 && r.frames[1].count == 1 && !r.frames[1].contacts[0].reserved, "press before HID off");
        CHECK(pub.reset(false) == TouchDelivery::Idle && pub.cancelPending, "HID-off reset defers cancellation");
        CHECK(pub.sample(0, 0, 0, false) == TouchDelivery::Idle && pub.cancelPending,
              "disabled zero sample must not consume deferred cancellation");
        push(pub.sample(0, 0, 0, true), 0, 0);
        CHECK(r.writeSeq == 3 && r.frames[2].contacts[0].reserved == 1u &&
              r.frames[3].count == 0u && !r.frames[3].contacts[0].reserved && !st.down,
              "HID-off reset emits cancellation before zero-contact lift and re-arms");
        push(pub.sample(1, 0, 1, true), 1, 0);
        CHECK(r.writeSeq == 4 && r.frames[4].count == 1u, "fresh press works after clean zero re-arm");

        // 1b. First enabled frame after HID-off reset is finger still held down.
        opd2515_touch::TouchPublisher pubHeld;
        TouchStream stHeld;
        DuoBarTouchRing rHeld = {};
        initTouchRing(&rHeld);
        auto pushHeld = [&](TouchDelivery d, uint32_t c, uint32_t cm) {
            if (d == TouchDelivery::Idle) return;
            const bool cancelOnly = (d == TouchDelivery::CancelOnly);
            const bool cancelBefore = (d == TouchDelivery::CancelThenSample);
            dispatchBarTouch(c, cm, cancelOnly, [&](uint32_t n) {
                if (stHeld.advance(n)) writeTouchRingFrame(&rHeld, n, nullptr, nullptr, nullptr, 120, 0);
            }, cancelBefore);
        };
        pushHeld(pubHeld.sample(1, 0, 1, true), 1, 0);
        CHECK(pubHeld.reset(false) == TouchDelivery::Idle, "HID-off reset while held defers cancel");
        pushHeld(pubHeld.sample(1, 0, 1, true), 1, 0);
        CHECK(rHeld.writeSeq == 2 && rHeld.frames[2].contacts[0].reserved == 1u && stHeld.down && stHeld.cancelled,
              "HID-off reset cancels held press on first enabled frame and inhibits contact");
        pushHeld(pubHeld.sample(0, 0, 1, true), 0, 0);
        CHECK(rHeld.writeSeq == 2 && stHeld.cancelled,
              "debouncing/tracked finger after HID-off reset cannot re-arm");
        pushHeld(pubHeld.sample(0, 0, 0, true), 0, 0);
        CHECK(rHeld.writeSeq == 3 && rHeld.frames[3].count == 0u && !stHeld.down,
              "true zero sample re-arms after HID-off held reset");
        pushHeld(pubHeld.sample(1, 0, 1, true), 1, 0);
        CHECK(rHeld.writeSeq == 4 && rHeld.frames[4].count == 1u, "next press succeeds after true zero");

        // 1c. First enabled frame after HID-off reset has count=0 but tracked=1.
        opd2515_touch::TouchPublisher pubDeb;
        TouchStream stDeb;
        DuoBarTouchRing rDeb = {};
        initTouchRing(&rDeb);
        auto pushDeb = [&](TouchDelivery d, uint32_t c, uint32_t cm) {
            if (d == TouchDelivery::Idle) return;
            const bool cancelOnly = (d == TouchDelivery::CancelOnly);
            const bool cancelBefore = (d == TouchDelivery::CancelThenSample);
            dispatchBarTouch(c, cm, cancelOnly, [&](uint32_t n) {
                if (stDeb.advance(n)) writeTouchRingFrame(&rDeb, n, nullptr, nullptr, nullptr, 120, 0);
            }, cancelBefore);
        };
        pushDeb(pubDeb.sample(1, 0, 1, true), 1, 0);
        (void)pubDeb.reset(false);
        pushDeb(pubDeb.sample(0, 0, 1, true), 0, 0);
        CHECK(rDeb.writeSeq == 2 && rDeb.frames[2].contacts[0].reserved == 1u && stDeb.down && stDeb.cancelled,
              "tracked zero after HID-off reset cancels press without re-arming");
        pushDeb(pubDeb.sample(1, 0, 1, true), 1, 0);
        CHECK(rDeb.writeSeq == 2 && stDeb.cancelled, "still inhibited until clean zero");
        pushDeb(pubDeb.sample(0, 0, 0, true), 0, 0);
        CHECK(rDeb.writeSeq == 3 && rDeb.frames[3].count == 0u && !stDeb.down, "clean zero re-arms");
    }

    // Regression 2: Zero touch samples while Duo bar is hidden/faulted or asleep,
    // followed by same-client recovery (first sample zero-contact vs still held).
    {
        // 2a. Hidden/faulted (hideGen increments) with zero samples, same client resumes, first sample is 0.
        TouchStream st;
        DuoBarTouchRing r = {};
        initTouchRing(&r);
        auto emit = [&](uint32_t n) { writeTouchRingFrame(&r, n, nullptr, nullptr, nullptr, 120, 0); };
        uint32_t hideGen = 0u;
        pushStreamFrame(st, 1u, true, hideGen, emit);
        CHECK(r.writeSeq == 1u && r.frames[1].count == 1u && !r.frames[1].contacts[0].reserved,
              "initial Duo bar press before hide");
        // Hardware overlay drops out (e.g. DPU fault or panel sleep) and recovers with zero touch samples in between.
        ++hideGen;
        // Same client receives first valid sample = 0 while bar is visible again.
        pushStreamFrame(st, 0u, true, hideGen, emit);
        CHECK(r.writeSeq == 3u && r.frames[2].contacts[0].reserved == 1u &&
              r.frames[3].count == 0u && !r.frames[3].contacts[0].reserved && !st.down,
              "same-client resume with zero sample cancels pre-hide press before lifting");
        pushStreamFrame(st, 1u, true, hideGen, emit);
        CHECK(r.writeSeq == 4u && r.frames[4].count == 1u, "next tap allowed after true zero sample");

        // 2b. Hidden/faulted with zero samples, same client resumes, finger is still held down (count=1).
        TouchStream stHeld;
        DuoBarTouchRing rHeld = {};
        initTouchRing(&rHeld);
        auto emitHeld = [&](uint32_t n) { writeTouchRingFrame(&rHeld, n, nullptr, nullptr, nullptr, 120, 0); };
        hideGen = 0u;
        pushStreamFrame(stHeld, 1u, true, hideGen, emitHeld);
        ++hideGen; // invisible -> visible with zero samples
        pushStreamFrame(stHeld, 1u, true, hideGen, emitHeld);
        CHECK(rHeld.writeSeq == 2u && rHeld.frames[2].contacts[0].reserved == 1u &&
              stHeld.down && stHeld.cancelled,
              "same-client resume while still held cancels old press and suppresses held frame");
        pushStreamFrame(stHeld, 1u, true, hideGen, emitHeld);
        CHECK(rHeld.writeSeq == 2u && stHeld.cancelled, "continued hold stays suppressed");
        pushStreamFrame(stHeld, 0u, true, hideGen, emitHeld);
        CHECK(rHeld.writeSeq == 3u && rHeld.frames[3].count == 0u && !stHeld.down,
              "true zero sample after held resume re-arms stream");
        pushStreamFrame(stHeld, 1u, true, hideGen, emitHeld);
        CHECK(rHeld.writeSeq == 4u && rHeld.frames[4].count == 1u, "new press works after lift");

        // 2c. Explicit sleep edge notification (noteHidden) with zero samples, same client resumes.
        TouchStream stSleep;
        DuoBarTouchRing rSleep = {};
        initTouchRing(&rSleep);
        auto emitSleep = [&](uint32_t n) { writeTouchRingFrame(&rSleep, n, nullptr, nullptr, nullptr, 120, 0); };
        hideGen = 5u;
        stSleep.seenHideGen = hideGen;
        pushStreamFrame(stSleep, 1u, true, hideGen, emitSleep);
        CHECK(stSleep.noteHidden(hideGen), "sleep edge cancels active uncancelled press immediately");
        emitSleep(kCancelTouch);
        CHECK(!stSleep.noteHidden(hideGen), "duplicate sleep cancel is idempotent");
        // Wake with zero samples during sleep; first sample is 0 -> ends cancelled gesture, no tap.
        pushStreamFrame(stSleep, 0u, true, hideGen, emitSleep);
        CHECK(rSleep.writeSeq == 3u && rSleep.frames[2].contacts[0].reserved == 1u &&
              rSleep.frames[3].count == 0u && !stSleep.down,
              "wake after sleep cancel finishes cancelled press cleanly");
        pushStreamFrame(stSleep, 1u, true, hideGen, emitSleep);
        CHECK(rSleep.writeSeq == 4u && rSleep.frames[4].count == 1u, "new press after sleep+lift works");
    }
}

int main() {
    using namespace opd2515_duo;

    testResetWhileHeld();

    // 1. Parameter sanitization & split geometry
    CHECK(sanitizeDuoBarPx(0u, 1680u, 2520u) == 0u, "0 disables duo bar");
    CHECK(sanitizeDuoBarPx(120u, 1680u, 2520u) == 120u, "120px valid on 1680x2520");
    CHECK(sanitizeDuoBarPx(128u, 1680u, 2520u) == 128u, "128px valid on 1680x2520");
    CHECK(sanitizeDuoBarPx(63u, 1680u, 2520u) == 0u, "below min rejected");
    CHECK(sanitizeDuoBarPx(248u, 1680u, 2520u) == 0u, "above max rejected");
    CHECK(sanitizeDuoBarPx(124u, 1680u, 2520u) == 0u, "unaligned (not %8) rejected");
    CHECK(sanitizeDuoBarPx(120u, 1920u, 1080u) == 0u, "non-builtin panel rejected");

    const PanelSplit split = computePanelSplit(1680u, 2520u, 120u);
    CHECK(split.barPx == 120u && split.mainW == 1680u && split.mainH == 2400u && split.mainOutY == 120u,
          "120px split yields 1680x2400 main at OUT_Y=120");
    CHECK((split.mainH % 16u) == 0u && (split.mainH * 10u / 25u) == 960u,
          "2400px is 16px-aligned and exact 960pt at 2.5x HiDPI");

    // 2. Touch partition & lossless linear remapping
    int32_t mapped = -1;
    CHECK(!mapTouchYToMainScreen(0, 120u, 2520u, mapped), "py=0 hits duo bar");
    CHECK(!mapTouchYToMainScreen(119, 120u, 2520u, mapped), "py=119 hits duo bar");
    CHECK(mapTouchYToMainScreen(120, 120u, 2520u, mapped) && mapped == 0, "py=120 maps to main top 0");
    CHECK(mapTouchYToMainScreen(2519, 120u, 2520u, mapped) && mapped == 2519, "py=2519 maps to main bottom 2519");
    CHECK(mapTouchYToMainScreen(1320, 120u, 2520u, mapped) && mapped >= 1259 && mapped <= 1261,
          "midpoint py=1320 maps to logical midpoint ~1260");
    CHECK(mapTouchYToMainScreen(50, 0u, 2520u, mapped) && mapped == 50, "barPx=0 passes through unchanged");

    // 3. Multi-touch frame split: one finger in duo bar + one in main screen
    const int32_t inXs[2] = { 400, 900 };
    const int32_t inYs[2] = { 60, 1320 };
    const int32_t inIds[2] = { 1, 2 };
    int32_t outXs[5] = {}, outYs[5] = {}, outIds[5] = {};
    uint32_t barContacts = 0u;
    const uint32_t mainCount = filterTouchFrameForMainScreen(
        2u, inXs, inYs, inIds, nullptr, nullptr, nullptr,
        120u, 2520u, 5u, outXs, outYs, outIds, nullptr, nullptr, nullptr, &barContacts
    );
    CHECK(mainCount == 1u && barContacts == 1u, "splits duo bar contact from main screen contact");
    CHECK(outXs[0] == 900 && outIds[0] == 2 && outYs[0] >= 1259 && outYs[0] <= 1261,
          "preserves main contact id/x and remaps y");

    // 4. Built-in display recognition includes 1680x2400 Duo-cropped mode
    CHECK(opd2515_orient::matchesOpdBuiltinGeometry(1680u, 2520u), "recognizes stock portrait");
    CHECK(opd2515_orient::matchesOpdBuiltinGeometry(2520u, 1680u), "recognizes stock landscape");
    CHECK(opd2515_orient::matchesOpdBuiltinGeometry(1680u, 2400u), "recognizes Duo-cropped portrait");
    CHECK(opd2515_orient::matchesOpdBuiltinGeometry(2400u, 1680u), "recognizes Duo-cropped landscape");
    CHECK(!opd2515_orient::matchesOpdBuiltinGeometry(2560u, 1440u), "external monitor still rejected");

    // 5. Split touch frame + shared touch ring (S2/S3)
    const int32_t sXs[4]  = { 100, 500, 900, 1500 };
    const int32_t sYs[4]  = {  50, 120, 119, 2519 };
    const int32_t sIds[4] = {   1,   2,   3,    4 };
    int32_t mXs[4] = {}, mYs[4] = {}, mIds[4] = {};
    int32_t bXs[4] = {}, bYs[4] = {}, bIds[4] = {};
    uint32_t bTotal = 0u;
    const uint32_t splitMain = splitTouchFrame(
        4u, sXs, sYs, sIds, nullptr, nullptr, nullptr,
        120u, 2520u, 4u, mXs, mYs, mIds, nullptr, nullptr, nullptr,
        4u, bXs, bYs, bIds, &bTotal);
    CHECK(splitMain == 2u && bTotal == 2u, "splitTouchFrame separates 2 bar + 2 main contacts");
    CHECK(bIds[0] == 1 && bXs[0] == 100 && bYs[0] == 50, "bar contact 0 raw coords preserved");
    CHECK(bIds[1] == 3 && bXs[1] == 900 && bYs[1] == 119, "bar contact 1 raw coords preserved");
    CHECK(mIds[0] == 2 && mYs[0] == 0, "main contact 0 remapped to y=0");
    CHECK(mIds[1] == 4 && mYs[1] == 2519, "main contact 1 remapped to y=2519");

    DuoBarTouchRing ring = {};
    initTouchRing(&ring);
    CHECK(ring.magic == kDuoTouchMagic && ring.version == kDuoTouchVersion && ring.writeSeq == 0u,
          "initTouchRing sets magic/version/seq");
    for (uint32_t k = 1u; k <= 40u; ++k) {
        const uint32_t seq = writeTouchRingFrame(&ring, 2u, bXs, bYs, bIds, 120u, k * 1000ULL);
        const DuoBarTouchFrame &fr = ring.frames[seq % kDuoTouchRingCap];
        CHECK(seq == k && ring.writeSeq == k && fr.seq == k && fr.count == 2u && fr.barPx == 120u,
              "writeTouchRingFrame records wrap-around frames");
    }
    const uint32_t liftSeq = writeTouchRingFrame(&ring, 0u, nullptr, nullptr, nullptr, 120u, 99999ULL);
    CHECK(liftSeq == 41u && ring.frames[liftSeq % kDuoTouchRingCap].count == 0u,
          "lift-off emits count=0 release frame");

    CHECK(sanitizeDuoBarPx(152, 1680, 2520) == 152, "last complete buffer");
    CHECK(sanitizeDuoBarPx(160, 1680, 2520) == 0, "first overflow");
    const opd2515_orient::OnlineDisplayInfo both[] = {
        {11, true, true, false, 0, 0, 2304, 1680}, {22, true, false, false, 0, 0, 1680, 2400}
    };
    CHECK(opd2515_orient::selectBuiltinDisplayId(both, 2, 11) == 22, "reject impossible external crop");
    const opd2515_orient::OnlineDisplayInfo compatOrderA[] = {
        {1, true,  true,  true, 0, 0, 1344, 1920},
        {2, false, false, true, 1, 0, 2400, 1680},
    };
    const opd2515_orient::OnlineDisplayInfo compatOrderB[] = { compatOrderA[1], compatOrderA[0] };
    CHECK(opd2515_orient::selectBuiltinDisplayId(compatOrderA, 2, 1) == 1,
          "unique isBuiltin 1344x1920 beats external 2400x1680 (ID 1 first)");
    CHECK(opd2515_orient::selectBuiltinDisplayId(compatOrderB, 2, 1) == 1,
          "unique isBuiltin 1344x1920 beats external 2400x1680 (ID 2 first)");
    CHECK(!opd2515_orient::planBuiltinMirrorMaster(compatOrderA, 2, 1, 0).shouldPromote,
          "never promote external 2400x1680 over builtin master (ID 1 first)");
    CHECK(!opd2515_orient::planBuiltinMirrorMaster(compatOrderB, 2, 1, 0).shouldPromote,
          "never promote external 2400x1680 over builtin master (ID 2 first)");
    uint16_t penY = 120 * 16;
    CHECK(mapPenY(penY, 120) && penY == 0, "pen and mirror start at the main origin");
    penY = 119 * 16;
    CHECK(!mapPenY(penY, 120), "a pen leaving the main display must lift");
    penY = 40319;
    CHECK(mapPenY(penY, 120) && penY == 40319, "last pen subpixel");
    for (int y = 120; y < 2520; ++y) {
        int32_t xPair[] = {10, 840}, yPair[] = {60, y}, idPair[] = {1, 2};
        const uint32_t n = splitTouchFrame(2, xPair, yPair, idPair, nullptr, nullptr, nullptr,
            120, 2520, 2, xPair, yPair, idPair, nullptr, nullptr, nullptr, 2, bXs, bYs, bIds, &bTotal);
        CHECK(n == 1 && bTotal == 1 && idPair[0] == 2 && bIds[0] == 1, "compact before dispatch");
        CHECK(yPair[0] == ((y - 120) * 2519 + 1199) / 2399, "one physical to HID conversion");
    }
    RegionContacts regions;
    CHECK(!regions.advance(1, 0, 0), "row 120 starts on desktop");
    CHECK(regions.advance(0, 1, 0) == 1 && regions.blocked == 1, "row 119 cancels the trackpad tap");
    CHECK(regions.advance(1, 0, 0) == 1 && regions.blocked == 1, "crossing back cannot press the mouse");
    regions.advance(0, 0, 0);
    CHECK(!regions.blocked && !regions.advance(2, 1, 0), "two independent contacts");
    CHECK(regions.advance(3, 0, 0) == 1 && regions.blocked == 1, "the desktop peer stays live");
    CHECK(snapshotOffset(1680, 2400, 6720) == 120 * 6720 && snapshotOffset(1680, 2520, 6720) == 0,
          "first desktop row follows the strip");
    CHECK(snapshotOffset(1680, 2400, 6720) + 2399 * 6720 == 2519 * 6720, "last row is visible");
    regions = {};
    regions.advance(0, 1, 0);
    regions.advance(1, 0, 0);
    regions.reject(1);
    regions.reject(1);
    regions.advance(1, 0, 0);
    CHECK(regions.blocked == 1, "palm suppression cannot resurrect a crossing contact");
    regions.reject(0);
    regions.advance(1, 0, 0);
    CHECK(!regions.blocked, "a lift during palm suppression releases the blocked ID");
    TouchStream stream = {};
    DuoBarTouchRing baseline = {};
    DuoBarTouchFrame latest = {};
    stream.down = true;
    resumeTouch(stream, baseline, 120);
    CHECK(nextTouch(baseline, ~uint64_t(0), latest) && latest.count && latest.contacts[0].reserved, "still down on resume");
    uint32_t lift = 0;
    stream.advance(lift);
    resumeTouch(stream, baseline, 120);
    CHECK(nextTouch(baseline, ~uint64_t(0), latest) && !latest.count, "lift while hidden resets first tap");
    uint32_t blocked = kCancelTouch;
    CHECK(!stream.advance(blocked) && !stream.down, "idle cancellation leaves next tap available");
    CHECK(!stream.advance(blocked, false) && !stream.down, "hidden mode switch is not a contact");
    blocked = 1;
    CHECK(stream.advance(blocked, true), "first tap after a hidden mode switch");
    blocked = 0;
    CHECK(stream.advance(blocked), "lift first tap");
    blocked = 1;
    CHECK(!stream.advance(blocked, false), "real contact starts while hidden");
    blocked = 1;
    CHECK(!stream.advance(blocked), "held hidden contact cannot tap on show");
    blocked = 0;
    CHECK(stream.advance(blocked), "lift re-arms input");
    blocked = 2;
    CHECK(!stream.advance(blocked), "desktop frame inhibits crossing");
    blocked = 1;
    CHECK(!stream.advance(blocked), "crossing into bar cannot start a press");
    blocked = 0;
    CHECK(stream.advance(blocked), "physical lift resets inhibition");
    uint32_t contacts = 1;
    CHECK(stream.advance(contacts), "press");
    contacts = kCancelTouch;
    CHECK(stream.advance(contacts) && contacts == kCancelTouch, "IC reset cancels press");
    contacts = 1;
    CHECK(!stream.advance(contacts), "ignore moves after reset");
    contacts = 0;
    CHECK(stream.advance(contacts) && !stream.down, "rearm after lift");
    CHECK(!canPresent(0, 0, false) && !canPresent(1ULL << 32, 1, true), "owner and full width");
    CHECK(canPresent(1, 1, false) && canPresent(0, 0, true), "takeover then disable");
    DuoBarTouchFrame snapshot = {};
    for (unsigned i = 0; i < 33; ++i) writeTouchRingFrame(&ring, 1, bXs, bYs, bIds, 120, i);
    CHECK(nextTouch(ring, liftSeq, snapshot) && snapshot.contacts[0].reserved == 1 &&
          snapshot.seq == ring.writeSeq, "lost cancellation invalidates whole batch");
    ring.writeSeq = UINT32_MAX;
    writeTouchRingFrame(&ring, 0, nullptr, nullptr, nullptr, 120, 0);
    CHECK(nextTouch(ring, UINT32_MAX, snapshot) && snapshot.seq == 0 && !snapshot.count,
          "wrap sequence to zero");
    if (gFailures > 0) {
        std::fprintf(stderr, "FAILED: duo_bar_host_test (%d failures)\n", gFailures);
        return 1;
    }
    std::printf("PASS: duo_bar_host_test (all checks passed)\n");
    return 0;
}
