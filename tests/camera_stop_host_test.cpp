// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515CameraStop.h: an app, the screen and the console stop and start a camera at the same time. The thread of a stream
// must never read a register after its clocks were switched off, and nobody may stop or be given the wrong stream.
//
// One caller waits for the thread, and while it has given the lock away others come and do all of theirs. What must hold is
// said by the rules in this file, not by the code under test.
#include "../board/opd2515/package/Opd2515CameraStop.h"

#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

namespace stops = opd2515_cam_stop;

static int gFail = 0;
static char gCase[160] = "";

#define EXPECT_TRUE(x) do { \
    if (!(x)) { \
        if (++gFail <= 20) std::fprintf(stderr, "FAIL %s:%d (%s): !(%s)\n", __FILE__, __LINE__, gCase, #x); \
    } \
} while (0)

enum Who : uint32_t { kStop, kStartFront, kStartRear, kWhoCount };
struct Event { Who who; uint32_t at; };       // somebody comes at this turn of the thread

// What the driver keeps, and the hardware.
class Camera {
public:
    Camera(uint32_t slow, std::vector<Event> events) : slow_(slow), events_(std::move(events)) {}

    void act(Who who) {
        EXPECT_TRUE(!locked_);
        locked_ = true;
        if (who == kStop) stop();
        else start(who);
        locked_ = false;
    }

    // Those who have not come yet come now, one after the other.
    void finish() {
        while (next_ < events_.size()) act(events_[next_++].who);
        for (uint32_t i = 0u; i < 4u; ++i) thread();
        EXPECT_TRUE(clocks_ == active_ && threadRuns_ == active_ && !stopReq_);
        EXPECT_TRUE(starts_ == ends_ + (active_ ? 1u : 0u));
    }

    // A restart of the tablet: everything is off at once, without the lock.
    void dies() { dies_ = true; }

    uint32_t rests() const { return rests_; }
    uint32_t ends() const { return ends_; }

private:
    struct Port {
        Camera  &c;
        Who      cam;
        bool     running() const { EXPECT_TRUE(c.locked_); return c.active_; }
        uint32_t number() const { EXPECT_TRUE(c.locked_); return c.no_; }
        bool     threadRuns() const { EXPECT_TRUE(c.locked_); return c.threadRuns_; }
        bool     stopping() const { EXPECT_TRUE(c.locked_); return c.stopReq_; }
        bool     wanted() const { EXPECT_TRUE(c.locked_); return c.cam_ == cam; }
        void ask() { EXPECT_TRUE(c.locked_ && c.active_); c.stopReq_ = true; }
        void rest(uint32_t n) {
            EXPECT_TRUE(c.locked_ && n != 0u);
            ++c.rests_;
            c.locked_ = false;
            c.others();
            c.thread();
            EXPECT_TRUE(!c.locked_);
            c.locked_ = true;
        }
        void tearDown() {
            EXPECT_TRUE(c.locked_ && c.active_ && c.stopReq_ && !c.threadRuns_);
            c.clocks_ = c.active_ = c.stopReq_ = false;
            ++c.ends_;
        }
    };

    void stop() {
        const uint32_t no = no_;
        Port p = { *this, kStop };
        stops::stopStream(p);
        EXPECT_TRUE(!active_ || no_ != no);
    }

    void start(Who cam) {
        Port p = { *this, cam };
        if (!stops::goesOn(p)) {
            EXPECT_TRUE(!active_ && !threadRuns_ && !clocks_);
            active_ = threadRuns_ = clocks_ = true;
            stopReq_ = false;
            cam_ = cam;
            ++no_;
            ++starts_;
        }
        EXPECT_TRUE(active_ && threadRuns_ && !stopReq_ && cam_ == cam);     // who asked for it has it, and it goes on
    }

    void others() {
        if (++turn_ > 200000u) {
            std::fprintf(stderr, "FAIL (%s): somebody waits for ever\n", gCase);
            std::exit(1);
        }
        while (next_ < events_.size() && events_[next_].at < turn_) act(events_[next_++].who);
    }

    // One turn: it reads a register of the receiver, without the lock, and then looks whether it has to end.
    void thread() {
        if (dies_) { active_ = threadRuns_ = clocks_ = stopReq_ = false; ++ends_; dies_ = false; }
        if (!threadRuns_) return;
        EXPECT_TRUE(clocks_);
        if (slow_ != 0u) { --slow_; return; }
        if (stopReq_) threadRuns_ = false;
    }

    uint32_t           slow_;                 // turns in which the thread does not get to that
    std::vector<Event> events_;
    size_t             next_ = 0u;
    uint32_t           turn_ = 0u, rests_ = 0u;
    bool               locked_ = false, dies_ = false;
    bool               active_ = false, stopReq_ = false, threadRuns_ = false, clocks_ = false;
    uint32_t           no_ = 0u, starts_ = 0u, ends_ = 0u;
    Who                cam_ = kStop;
};

// A thread that gets no time for two minutes. The clocks stay on until it has ended.
static void testSlowThread() {
    for (const uint32_t slow : { 0u, 1u, 199u, 200u, 299u, 300u, 301u, 60000u }) {
        std::snprintf(gCase, sizeof(gCase), "thread late by %u turns", slow);
        Camera stop(slow, {});
        stop.act(kStartFront);
        stop.act(kStop);
        EXPECT_TRUE(stop.rests() == slow + 1u && stop.ends() == 1u);
        stop.finish();
        Camera change(slow, {});
        change.act(kStartFront);
        change.act(kStartRear);
        EXPECT_TRUE(change.rests() == slow + 1u && change.ends() == 1u);
        change.finish();
    }
}

// The front camera runs. One caller comes, and two others at every moment of its wait, or after it.
static void testAllAtOnce() {
    for (uint32_t slow = 0u; slow < 4u; ++slow)
    for (uint32_t a = 0u; a < kWhoCount; ++a) for (uint32_t b = 0u; b < kWhoCount; ++b) for (uint32_t c = 0u; c < kWhoCount; ++c)
    for (uint32_t atB = 0u; atB < 6u; ++atB) for (uint32_t atC = atB; atC < 6u; ++atC) {
        std::snprintf(gCase, sizeof(gCase), "slow %u, first %u, then %u at %u and %u at %u", slow, a, b, atB, c, atC);
        Camera cam(slow, { { static_cast<Who>(b), atB }, { static_cast<Who>(c), atC } });
        cam.act(kStartFront);
        cam.act(static_cast<Who>(a));
        cam.finish();
    }
}

static void testRestart() {
    std::snprintf(gCase, sizeof(gCase), "everything off during the wait");
    Camera cam(5u, {});
    cam.act(kStartRear);
    cam.dies();
    cam.act(kStop);
    EXPECT_TRUE(cam.rests() == 1u && cam.ends() == 1u);
    cam.finish();
}

static void testLog() {
    std::snprintf(gCase, sizeof(gCase), "log");
    uint32_t lines = 0u, first = 0u;
    for (uint32_t n = 1u; n <= 60000u; ++n) {     // two minutes
        if (!stops::tellsWait(n)) continue;
        if (first == 0u) first = n * stops::kRestMs;
        ++lines;
    }
    EXPECT_TRUE(first == 600u && lines == 5u);
}

int main() {
    testSlowThread();
    testAllAtOnce();
    testRestart();
    testLog();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_stop_host_test: %d FAILURES\n", gFail);
        return 1;
    }
    std::printf("camera_stop_host_test: ALL 4 SUITES PASSED (slow thread, several at once, restart, log)\n");
    return 0;
}
