// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for Opd2515CameraRing.h, Opd2515IrqSleep.h and the write engine in Opd2515CameraCsid.h: no frame is lost or destroyed on
// the way from the write engine to a reader.
//
// A sensor, a write engine and a receiver are simulated, and the driver's code runs against them: each access to a register takes a
// microsecond, and longer times pass in steps of up to 20.
// How the simulated hardware behaves is taken from OPPO's sources, not from the code under test: cam_irq_controller.c (a clear
// register keeps its value, one command makes all of them count), cam_vfe_bus_ver3.c (one address for each frame, a counter of
// the waiting ones).
#include "../board/opd2515/package/Opd2515CameraCsid.h"
#include "../board/opd2515/package/Opd2515CameraRing.h"
#include "../board/opd2515/package/Opd2515IrqSleep.h"

#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace csid = opd2515_cam_csid;
namespace ring = opd2515_cam_ring;

constexpr uint32_t kRdiSof = 1u << 12;   // the sensor has begun a frame

static int gFail = 0;
static std::string gCase;

#define EXPECT_TRUE(x) do { \
    if (!(x)) { \
        if (++gFail <= 20) std::fprintf(stderr, "FAIL %s:%d (%s): !(%s)\n", __FILE__, __LINE__, gCase.c_str(), #x); \
    } \
} while (0)

// ---- Status registers of the receiver ----
struct Receiver {
    std::map<uint32_t, uint32_t> status, clear;   // by the offset of the status register
    std::map<uint32_t, uint32_t> clearOf = {
        { csid::kCsidTopClear, csid::kCsidTopStatus }, { csid::kCsidBufClear, csid::kCsidBufStatus },
        { csid::kCsidRxClear, csid::kCsidRxStatus }, { csid::kCsidRdiClear, csid::kCsidRdiStatus },
    };
    uint32_t rd(uint32_t off) { return status[off]; }
    void wr(uint32_t off, uint32_t v) {
        if (clearOf.count(off) != 0u) clear[clearOf[off]] = v;
        if (off == csid::kCsidIrqCmd && (v & 1u) != 0u) {
            for (auto &c : clear) status[c.first] &= ~c.second;
        }
    }
};

static void testWhy() {
    gCase = "why";
    EXPECT_TRUE(csid::kWm == 0x2c00u);
    csid::EngineState s = {};
    EXPECT_TRUE(std::strcmp(csid::whyStopped(s), "no address left") == 0);
    s.fifo = 1u;
    EXPECT_TRUE(std::strcmp(csid::whyStopped(s), "it still has addresses") == 0);
    s.overflow = 1u << 3;   // another client
    EXPECT_TRUE(std::strcmp(csid::whyStopped(s), "it still has addresses") == 0);
    s.overflow = 1u << 23;
    EXPECT_TRUE(std::strcmp(csid::whyStopped(s), "overflow") == 0);
}

// ---- Sensor, engine, thread and reader ----
static uint32_t gSeed = 1u;
static uint32_t dice(uint32_t n) {
    gSeed = gSeed * 1664525u + 1013904223u;
    return static_cast<uint32_t>((static_cast<uint64_t>(gSeed) * n) >> 32);
}

struct Setup {
    uint32_t frameUs = 33320u, writeUs = 24480u;   // the front camera, lines * time of a line
    uint32_t frames = 1500u;
    uint32_t stallUs = 0u, stallOneIn = 0u;        // the thread is late by up to so much
    uint32_t reportLostOneIn = 0u, tornOneIn = 0u;
    uint32_t echoOneIn = 0u;                       // a report without a frame
    uint32_t busyUs = 0u, busyEvery = 0u;          // a program does something else for so long after every so many frames
    uint32_t drainAt = 0u;                         // the engine loses its addresses before this frame
    uint32_t silentFrom = 0u, silentFor = 0u;      // frames the sensor leaves out
    uint32_t stallFrom = 0u, stallFor = 0u;        // the engine has addresses and writes none of these frames
    uint32_t stallEvery = 1000000u;                // and again so many frames later
    uint32_t startUs = 5000u;
    bool     irq = false;                          // the thread waits for the interrupt
    uint32_t irqLostOneIn = 0u;
};

struct Result {
    uint32_t lost = 0u, torn = 0u, counted = 0u, restarts = 0u, waits = 0u, silent = 0u, unreported = 0u, late = 0u;
    uint32_t read = 0u, notRead = 0u, longestUs = 0u;
    uint32_t turns = 0u, irqLost = 0u;
};

class World {
public:
    static constexpr uint32_t kGrain = 20u;
    explicit World(const Setup &s) : s_(s) { std::memset(slot_, 0, sizeof(slot_)); }

    Result run() {
        ring::begin(&ring_, ns(), 0u);
        ring::fill(&ring_, *this);
        const uint64_t end = s_.startUs + static_cast<uint64_t>(s_.frames + s_.silentFor + 4u) * s_.frameUs;
        while (now_ < end) {
            kick_ = false;
            ++res_.turns;
            const bool reported = thread();
            if (!s_.irq) pass(1000u + dice(200u));
            else if (!reported) (void)opd2515_irq_sleep::sleepForWork(watch_, *this, ring::restMs(ring_, ns(), s_.frameUs * 1000ull));
            if (s_.stallOneIn != 0u && dice(s_.stallOneIn) == 0u) pass(dice(s_.stallUs));
        }
        for (uint32_t f = 1u; f <= sent_; ++f) {
            if (state_[f] == kTornFrame) ++res_.torn;
            else if (state_[f] != kPublished && f + 2u < sent_) ++res_.lost;
        }
        res_.irqLost = watch_.lost;
        return res_;
    }

    // The driver's sleep. The line is edge-triggered: an edge while it is closed fires when it is opened.
    bool kicked() const { return kick_; }
    bool entries() { return (rd(csid::kCsidBufStatus) & csid::kBufDoneRdi0) != 0u; }
    void arm() { open_ = true; fire(); }
    void pause() { pass(1000u); }
    uint64_t interrupts() const { return taken_; }
    bool wait(uint32_t ms) {
        for (uint32_t us = 0u; us < ms * 1000u && !kick_; us += kGrain) pass(kGrain);
        pass(20u + dice(100u));
        return kick_;
    }

    // The driver's view
    uint32_t rd(uint32_t off) { pass(1u); return hw_.rd(off); }
    void wr(uint32_t off, uint32_t v) { pass(1u); hw_.wr(off, v); }
    bool whole(uint32_t b) { return slot_[b].head && slot_[b].tail; }
    void look() {}
    void give(uint32_t b) {
        EXPECT_TRUE(b < ring::kSlots && b != static_cast<uint32_t>(writing_));
        for (const uint32_t q : fifo_) EXPECT_TRUE(q != b);
        EXPECT_TRUE(!whole(b) || (state_[slot_[b].frame] != kWritten && slot_[b].frame != last_));   // not given to anybody yet, or just now
        // The marks are written now. A thread that was late has given the frames their time too late, so less is left; the engine itself
        // writes later than that.
        EXPECT_TRUE(b != reading_ || now_ >= readFrom_ + (s_.stallOneIn != 0u ? s_.frameUs / 3u : readUs()));
        slot_[b].head = slot_[b].tail = false;
        fifo_.push_back(b);
        EXPECT_TRUE(fifo_.size() <= 3u);
    }

private:
    enum State : uint8_t { kSent, kDropped, kWritten, kTornFrame, kPublished };
    uint64_t ns() const { return now_ * 1000u + 7000000000u; }

    void fire() {
        if (!edge_ || !open_) return;
        edge_ = open_ = false;
        kick_ = true;
        ++taken_;
    }

    void report() {
        uint32_t &st = hw_.status[csid::kCsidBufStatus];
        if ((st & csid::kBufDoneRdi0) == 0u && (s_.irqLostOneIn == 0u || dice(s_.irqLostOneIn) != 0u)) edge_ = true;
        st |= csid::kBufDoneRdi0;
        fire();
    }

    // The next step: not longer than the grain, and never past a moment at which something happens.
    uint32_t step(uint32_t us) const {
        uint32_t n = us < kGrain ? us : kGrain;
        if (now_ < s_.startUs) return now_ + n > s_.startUs ? static_cast<uint32_t>(s_.startUs - now_) : n;
        const uint32_t in = static_cast<uint32_t>((now_ - s_.startUs) % s_.frameUs);
        for (const uint32_t at : { s_.writeUs / 2u, s_.writeUs, s_.frameUs }) if (in < at && in + n > at) n = at - in;
        return n;
    }

    // The sensor and the engine go on by themselves.
    void pass(uint32_t us) {
        for (uint32_t n = 0u; us > 0u; us -= n) {
            n = step(us);
            now_ += n;
            hw_.status[csid::kCsidRxStatus] |= 0xffu;
            if (now_ < s_.startUs) continue;
            const uint64_t t = now_ - s_.startUs;
            const uint32_t no = static_cast<uint32_t>(t / s_.frameUs), in = static_cast<uint32_t>(t % s_.frameUs);
            const bool silent = s_.silentFor != 0u && no >= s_.silentFrom && no < s_.silentFrom + s_.silentFor;
            if (in == 0u && !silent) {
                ++sent_;
                state_.resize(sent_ + 1u, kSent);
                hw_.status[csid::kCsidRdiStatus] |= kRdiSof;
                if (s_.drainAt == sent_) fifo_.clear();
                writing_ = -1;
                const bool stalls = sent_ >= s_.stallFrom && (sent_ - s_.stallFrom) % s_.stallEvery < s_.stallFor;
                if (fifo_.empty() || stalls) {
                    state_[sent_] = kDropped;
                } else {
                    writing_ = static_cast<int>(fifo_.front());
                    fifo_.pop_front();
                    slot_[writing_].frame = sent_;
                    slot_[writing_].head = true;
                    cut_ = s_.tornOneIn != 0u && dice(s_.tornOneIn) == 0u;
                    if (writing_ == static_cast<int>(reading_)) EXPECT_TRUE(now_ >= readFrom_ + readUs());
                }
            }
            if (in == s_.writeUs && writing_ >= 0) {
                slot_[writing_].tail = !cut_;
                state_[slot_[writing_].frame] = cut_ ? kTornFrame : kWritten;
                writing_ = -1;
                if (s_.reportLostOneIn == 0u || dice(s_.reportLostOneIn) != 0u) report();
            }
            if (s_.echoOneIn != 0u && in == s_.writeUs / 2u && dice(s_.echoOneIn) == 0u) {
                report();
            }
            if (!locked_) reader();
        }
    }

    // One turn of the driver's thread
    bool thread() {
        locked_ = true;
        const csid::Events e = csid::acknowledge(*this);
        if ((e.rdi & kRdiSof) != 0u) ++sofs_;
        const uint64_t frameNs = s_.frameUs * 1000ull;
        const bool reported = (e.buf & csid::kBufDoneRdi0) != 0u;
        const ring::Turn t = ring::turn(&ring_, *this, reported, sofs_, ns(), frameNs);
        res_.counted += t.torn;
        res_.restarts += t.found == ring::kRestarted;
        res_.waits += t.found == ring::kWaiting;
        res_.silent += t.found == ring::kSilent;
        res_.unreported += t.unreported;
        if (t.frames > 1u) res_.late += t.frames - 1u;
        const uint64_t at = ns();
        for (uint32_t k = 0u; k < t.frames; ++k) {
            const uint32_t b = t.slot[k];
            locked_ = false;
            pass(2000u);   // the cache
            locked_ = true;
            const uint32_t f = slot_[b].frame;
            EXPECT_TRUE(whole(b) && state_[f] == kWritten);
            EXPECT_TRUE(f > last_);
            state_[f] = kPublished;
            if (last_ != 0u && now_ - lastAt_ > res_.longestUs) res_.longestUs = static_cast<uint32_t>(now_ - lastAt_);
            last_ = f;
            lastAt_ = now_;
            (void)ring::publish(&ring_, b, at - (t.frames - 1u - k) * frameNs);
            ring::fill(&ring_, *this);
        }
        locked_ = false;
        return reported || t.found == ring::kFrames;
    }

    // A program that takes every frame it can get, and reads it for as long as it may.
    uint32_t readUs() const { return s_.frameUs * 2u / 3u; }
    void reader() {
        if (now_ < readFrom_ + readUs() + busy_) return;
        const ring::Frame f = ring::frameAfter(ring_, read_, ns(), s_.frameUs * 1000ull);
        reading_ = ring::kNoSlot;
        if (f.seq == 0u) return;
        EXPECT_TRUE(f.seq > read_ && f.slot < ring::kSlots && whole(f.slot));
        if (read_ != 0u) {
            res_.notRead += static_cast<uint32_t>(f.seq - read_ - 1u);
            EXPECT_TRUE(f.at > readAt_);
        }
        read_ = f.seq;
        readAt_ = f.at;
        reading_ = f.slot;
        readFrom_ = now_;
        ++res_.read;
        busy_ = s_.busyEvery != 0u && res_.read % s_.busyEvery == 0u ? s_.busyUs : 0u;
    }

    struct Slot { bool head, tail; uint32_t frame; };
    const Setup          s_;
    Result               res_;
    Receiver             hw_;
    ring::Ring           ring_ = {};
    uint64_t             now_ = 0u, lastAt_ = 0u, readFrom_ = 0u, readAt_ = 0u;
    uint64_t             read_ = 0u;
    uint32_t             sent_ = 0u, last_ = 0u, sofs_ = 0u, reading_ = ring::kNoSlot, busy_ = 0u;
    int                  writing_ = -1;
    bool                 cut_ = false, locked_ = true;
    bool                 open_ = false, edge_ = false, kick_ = false;
    uint64_t             taken_ = 0u;
    opd2515_irq_sleep::Watch watch_;
    std::deque<uint32_t> fifo_;
    Slot                 slot_[ring::kSlots];
    std::vector<State>   state_ = { kSent };
};

static Result play(const char *name, const Setup &s) {
    gCase = name;
    gSeed = 1u;
    const Result r = World(s).run();
    EXPECT_TRUE(r.counted == r.torn || s.echoOneIn != 0u);
    return r;
}

static Setup slow() {   // 15 a second ("cam vts")
    Setup s;
    s.frameUs = 66667u;
    s.writeUs = 32500u;
    return s;
}

static Setup full() {   // every pixel of the rear sensor, 20 a second: 1.25 ms from the end of a frame to the next one
    Setup s;
    s.frameUs = 50000u;
    s.writeUs = 48750u;
    return s;
}

static void testGoodDays() {
    for (const Setup &s : { Setup(), slow(), full() }) {
        const Result r = play("nothing special", s);
        EXPECT_TRUE(r.lost == 0u && r.torn == 0u && r.restarts == 0u && r.waits == 0u && r.unreported == 0u && r.late == 0u);
        EXPECT_TRUE(r.read + 2u >= s.frames && r.notRead == 0u);
        EXPECT_TRUE(r.longestUs < s.frameUs + 4000u);
    }
}

// The engine has addresses for the frame it writes and the next one, so the thread may be late by a frame and the pause
// after it. Two frames are finished then, and a reader gets both.
static void testLateThread() {
    for (Setup s : { Setup(), slow(), full() }) {
        s.stallOneIn = 20u;
        s.stallUs = 2u * s.frameUs - s.writeUs - 4000u;
        const Result r = play("late thread", s);
        if (s.stallUs > s.frameUs) EXPECT_TRUE(r.late > 10u);   // the pause of full() is too short for two at once
        EXPECT_TRUE(r.lost == 0u && r.restarts == 0u && r.waits == 0u);
        EXPECT_TRUE(r.notRead == 0u);
        s.stallUs = 4u * s.frameUs;   // now frames are lost, but it goes on by itself
        const Result far = play("very late thread", s);
        EXPECT_TRUE(far.lost > 0u && far.restarts == 0u);
    }
}

static void testLostReports() {
    for (Setup s : { Setup(), slow(), full() }) {
        s.reportLostOneIn = 25u;
        const Result r = play("lost reports", s);
        EXPECT_TRUE(r.unreported > 30u);
        EXPECT_TRUE(r.lost == 0u && r.restarts == 0u && r.waits == 0u && r.notRead == 0u);
        EXPECT_TRUE(r.longestUs < s.frameUs * 5u / 4u + 5000u);
        s.reportLostOneIn = 1u;   // not a single one
        const Result none = play("no reports", s);
        EXPECT_TRUE(none.lost == 0u && none.restarts == 0u);
    }
}

static void testTornFrames() {
    for (Setup s : { Setup(), slow(), full() }) {
        s.tornOneIn = 6u;   // often two in a row
        const Result r = play("torn frames", s);
        EXPECT_TRUE(r.torn > 150u && r.lost == 0u && r.restarts == 0u);
        // The engine is through with the address of a torn frame. It gets another one at once, or a thread that is late next costs a frame.
        s.stallOneIn = 20u;
        s.stallUs = s.frameUs * 2u / 3u;
        const Result both = play("torn frames and a late thread", s);
        EXPECT_TRUE(both.torn > 150u && both.lost == 0u && both.restarts == 0u);
        s.stallOneIn = 0u;
        s.tornOneIn = 0u;
        s.echoOneIn = 9u;
        const Result echo = play("reports without a frame", s);
        EXPECT_TRUE(echo.lost == 0u && echo.restarts == 0u);
    }
}

static void testStops() {
    for (Setup s : { Setup(), slow(), full() }) {
        s.frames = 300u;
        s.drainAt = 100u;
        const Result r = play("engine without addresses", s);
        EXPECT_TRUE(r.restarts == 0u && r.waits == 1u);
        EXPECT_TRUE(r.lost >= 3u && r.lost <= 6u && r.longestUs < 6u * s.frameUs + 5000u);
        for (uint32_t at : { 1u, 2u, 100u }) for (bool irq : { false, true }) {
            s.drainAt = at;
            s.irq = irq;
            const Result wrong = play("engine without addresses, early and late", s);
            EXPECT_TRUE(wrong.restarts == 0u && wrong.waits == 1u && wrong.torn == 0u);
            EXPECT_TRUE(wrong.lost >= 3u && wrong.lost <= (at == 1u ? 16u : 6u) && wrong.longestUs < 6u * s.frameUs + 5000u);
            EXPECT_TRUE(wrong.read + wrong.lost + 4u >= s.frames && wrong.notRead == 0u);
        }
        s.irq = false;
        s.drainAt = 0u;
        // The engine stands still and keeps its addresses: nothing is lost once it goes on.
        s.stallFrom = 100u;
        for (uint32_t n = 1u; n <= 12u; ++n) for (bool irq : { false, true }) {
            s.stallFor = n;
            s.irq = irq;
            const Result on = play("engine stands still for a few pictures", s);
            EXPECT_TRUE(on.restarts == 0u && on.torn == 0u && on.notRead == 0u && on.lost <= n + 1u);
        }
        s.irq = false;
        s.stallFor = 0u;
        s.silentFrom = 100u;
        s.silentFor = 40u;
        const Result quiet = play("sensor silent", s);
        EXPECT_TRUE(quiet.lost == 0u && quiet.restarts == 0u && quiet.silent > 3u);
        s.silentFor = 0u;
        s.startUs = 900000u;
        const Result slow = play("sensor starts late", s);
        EXPECT_TRUE(slow.lost == 0u && slow.restarts == 0u && slow.silent == 1u);
    }
    // One that says that it has addresses and writes nothing: one more, then none, and after 5 s all are new.
    struct Never {
        uint32_t given = 0u;
        bool whole(uint32_t) { return false; }
        void give(uint32_t) { ++given; }
        void look() {}
    } port;
    ring::Ring r = {};
    ring::begin(&r, 1000u, 0u);
    ring::fill(&r, port);
    const uint64_t frame = 33320000u;
    (void)ring::publish(&r, 3u, 1000u);
    EXPECT_TRUE(port.given == 2u && ring::turn(&r, port, false, 9u, 1000u + 119000000u, frame).found == ring::kNothing);
    EXPECT_TRUE(ring::turn(&r, port, false, 9u, 1000u + 121000000u, frame).found == ring::kWaiting && port.given == 3u);
    EXPECT_TRUE(ring::turn(&r, port, false, 9u, 1000u + 243000000u, frame).found == ring::kSilent && port.given == 3u);
    EXPECT_TRUE(ring::turn(&r, port, false, 12u, 1000u + 365000000u, frame).found == ring::kWaiting && port.given == 3u);
    EXPECT_TRUE(r.queued == 3u && r.seq[3] == 1u);   // the last frame stays with the readers
    uint64_t t = 1000u + 365000000u;
    uint32_t sofs = 12u, turns = 0u;
    while (r.restarts == 0u && ++turns < 100u) (void)ring::turn(&r, port, false, sofs += 4u, t += 122000000u, frame);
    EXPECT_TRUE(r.restarts == 1u && turns == 39u && port.given == 5u && r.queued == 2u);

    r = {};
    ring::begin(&r, 1000u, 0u);
    ring::fill(&r, port);
    EXPECT_TRUE(ring::turn(&r, port, true, 0u, 1000u + 500000u, frame).found == ring::kNothing);   // left over from before
    EXPECT_TRUE(ring::turn(&r, port, true, 0u, 1000u + 30000000u, frame).found == ring::kTorn);
}

// The engine keeps its addresses and writes nothing for a while. When it goes on by itself, it takes them in the old order,
// so the driver must still have the same order: new addresses meanwhile would come behind the old ones.
static void testStalls() {
    for (Setup s : { Setup(), slow(), full() }) {
        s.frames = 60u;
        s.stallFrom = 10u;
        for (uint32_t n = 1u; n <= 40u; n += n < 16u ? 1u : 6u) {
            s.stallFor = n;
            s.irq = n % 2u != 0u;
            const Result r = play("stall", s);
            EXPECT_TRUE(r.restarts == 0u && r.torn == 0u && r.waits >= (n > 4u ? 1u : 0u));
            EXPECT_TRUE(r.lost + 1u >= n && r.lost <= n + 1u);
            EXPECT_TRUE(r.read + r.lost + 4u >= s.frames && r.notRead == 0u);
        }
        s.stallEvery = 30u;   // one after the other, with frames between them
        s.stallFor = 6u;
        s.frames = 190u;
        const Result again = play("stalls again and again", s);
        EXPECT_TRUE(again.torn == 0u && again.restarts == 0u && again.waits >= 6u && again.lost <= 42u);
    }
}

static void testNextSlot() {
    gCase = "next slot";
    ring::Ring r = {};
    ring::begin(&r, 0u, 0u);
    r.newest = 6u;
    r.seq[0] = 5u;
    r.seq[1] = 6u;
    r.seq[2] = 4u;
    r.seq[3] = 3u;
    EXPECT_TRUE(ring::nextSlot(r) == 3u);
    r.order[r.queued++] = 3u;
    EXPECT_TRUE(ring::nextSlot(r) == 2u);
    r.taken = 1u << 2;
    EXPECT_TRUE(ring::nextSlot(r) == 0u);
    r.order[r.queued++] = 0u;
    EXPECT_TRUE(ring::nextSlot(r) == ring::kNoSlot);
}

// Frames 7 to 9 are in the ring, 7 has just been taken for the engine.
static void testReaders() {
    gCase = "readers";
    ring::Ring r = {};
    ring::begin(&r, 0u, 0u);
    const uint64_t frame = 33000000u, t9 = 1000000000u;
    r.newest = 9u;
    r.seq[2] = 8u;
    r.at[2] = t9 - frame;
    r.seq[3] = 9u;
    r.at[3] = t9;
    EXPECT_TRUE(ring::frameAfter(r, 9u, t9, frame).seq == 0u);
    EXPECT_TRUE(ring::frameAfter(r, 8u, t9, frame).slot == 3u);
    const ring::Frame f = ring::frameAfter(r, 7u, t9 + 1000000u, frame);
    EXPECT_TRUE(f.seq == 8u && f.slot == 2u && f.at == t9 - frame);
    EXPECT_TRUE(ring::frameAfter(r, 5u, t9 + 1000000u, frame).seq == 8u);
    EXPECT_TRUE(ring::frameAfter(r, 7u, t9 + 8000000u, frame).seq == 8u);
    EXPECT_TRUE(ring::frameAfter(r, 7u, t9 + 11000000u, frame).seq == 9u);   // the engine gets the slot of 8 in 22 ms
    EXPECT_TRUE(ring::frameAfter(r, 0u, t9, frame).seq == 9u);               // a reader that begins
}

// A program reads each frame for two thirds of a frame time, and now and then it is busy with something else after that. It is in time for
// the next frame until a quarter of a frame time after the one behind that has ended: then it gets every frame. When it comes later
// it misses some, but what it gets is never written over while it reads (World::give() and World::pass() look at that).
static void testLateReader() {
    for (Setup s : { Setup(), slow(), full() }) for (bool irq : { false, true }) {
        s.frames = 200u;
        s.irq = irq;
        s.busyEvery = 20u;
        for (uint32_t n = 0u; n <= 32u; ++n) {
            s.busyUs = s.frameUs * n / 8u;
            const Result r = play("late reader", s);
            EXPECT_TRUE(r.lost == 0u && r.torn == 0u && r.restarts == 0u);
            if (n <= 11u) EXPECT_TRUE(r.notRead == 0u && r.read + 4u >= s.frames);
            if (n >= 16u) EXPECT_TRUE(r.notRead >= 5u && r.notRead <= 40u);
        }
    }
}

// The same with the interrupt. Everything that goes wrong must end as well as with the look every millisecond.
static void testInterrupt() {
    for (Setup s : { Setup(), slow(), full() }) {
        s.irq = true;
        const Result r = play("interrupt", s);
        EXPECT_TRUE(r.lost == 0u && r.torn == 0u && r.restarts == 0u && r.unreported == 0u && r.late == 0u && r.notRead == 0u);
        EXPECT_TRUE(r.irqLost == 0u && r.longestUs < s.frameUs + 1000u);
        EXPECT_TRUE(r.turns < 4u * s.frames);
        s.irqLostOneIn = 20u;
        const Result gone = play("lost interrupts", s);
        EXPECT_TRUE(gone.irqLost > 30u && gone.lost == 0u && gone.restarts == 0u && gone.notRead == 0u);
        EXPECT_TRUE(gone.longestUs < s.frameUs * 5u / 4u + 5000u);
        s.irqLostOneIn = 1u;
        const Result never = play("no interrupts", s);
        EXPECT_TRUE(never.lost == 0u && never.restarts == 0u);
        s.irqLostOneIn = 0u;
        s.reportLostOneIn = 25u;
        const Result quiet = play("interrupt, lost reports", s);
        EXPECT_TRUE(quiet.unreported > 30u && quiet.lost == 0u && quiet.restarts == 0u);
        s.reportLostOneIn = 0u;
        s.tornOneIn = 6u;
        const Result torn = play("interrupt, torn frames", s);
        EXPECT_TRUE(torn.torn > 150u && torn.lost == 0u && torn.restarts == 0u);
        s.tornOneIn = 0u;
        s.stallOneIn = 20u;
        s.stallUs = 2u * s.frameUs - s.writeUs - 4000u;
        const Result late = play("interrupt, late thread", s);
        EXPECT_TRUE((late.late > 10u || s.stallUs < s.frameUs) && late.lost == 0u && late.restarts == 0u && late.notRead == 0u);
        s.stallOneIn = 0u;
        s.frames = 300u;
        s.drainAt = 100u;
        const Result empty = play("interrupt, engine without addresses", s);
        EXPECT_TRUE(empty.restarts == 0u && empty.waits == 1u && empty.lost >= 3u && empty.lost <= 6u);
    }
    gCase = "rest";
    ring::Ring r = {};
    ring::begin(&r, 5000000000u, 0u);
    EXPECT_TRUE(ring::restMs(r, 5000000000u, 40000000u) == 50u);
    EXPECT_TRUE(ring::restMs(r, 5049999999u, 40000000u) == 1u);
    EXPECT_TRUE(ring::restMs(r, 5050000000u, 40000000u) == 8u && ring::restMs(r, 9050000000u, 40000000u) == 8u);
}

int main() {
    testWhy();
    testGoodDays();
    testLateThread();
    testLostReports();
    testTornFrames();
    testStops();
    testStalls();
    testNextSlot();
    testReaders();
    testLateReader();
    testInterrupt();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_ring_host_test: %d FAILURES\n", gFail);
        return 1;
    }
    std::printf("camera_ring_host_test: ALL 11 SUITES PASSED (late thread, lost reports, torn frames, restarts, stalls, readers, interrupt)\n");
    return 0;
}
