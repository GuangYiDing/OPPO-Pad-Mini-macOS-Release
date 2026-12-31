// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): the four slots of a camera's ring. Which ones the write engine has, which frame is in the others,
// what to do when it reports a frame or is silent, and which frame a reader gets. No kernel dependency:
// tests/camera_ring_host_test.cpp builds this file too.
//
// The engine takes one address for each frame, in the order they were written, and drops a frame when it has none. It says
// only that a frame is finished, not which one. So each slot is marked before the engine gets it (0xa5 at its beginning and
// its end), and the marks tell. Several frames can be finished at once when the thread was late, and one can be finished
// without a report.
#ifndef OPD2515_CAMERA_RING_H
#define OPD2515_CAMERA_RING_H

#include "Opd2515CameraProto.h"

namespace opd2515_cam_ring {

constexpr uint32_t kSlots = opd2515_cam::kCamRingSlots, kNoSlot = kSlots;

// Addresses the engine has: of the frame it writes and of the next one. Stock gives it no more either: cam_isp_context.c
// refuses a request when two are not finished. The other two slots are the last frame and the one before, for the readers.
constexpr uint32_t kDepth = 2u;

struct Ring {
    uint8_t  order[kSlots];  // slots the engine has, in the order it takes them
    uint32_t queued;         // how many
    bool     doubt;          // it reported a frame, and none was whole: order[0] may still be to come
    bool     early;          // the report of the last frame may still come
    uint32_t taken;          // bits: slots with a finished frame that has no number yet
    uint64_t seq[kSlots];    // number of the frame in the slot, 0 = none
    uint64_t at[kSlots];     // when it ended, ns
    uint64_t newest;         // number of the last frame
    uint64_t lastNs;         // when the last frame ended, or the start
    uint32_t sofs;           // frames the sensor had begun by then
    uint32_t restarts;
    uint32_t waits;          // kWaiting in a row
};

// The engine has no address yet, and *r is all zero. `sofs`: see turn().
static inline void begin(Ring *r, uint64_t now, uint32_t sofs) {
    r->lastNs = now;
    r->sofs = sofs;
}

// ---- Slots for the engine ----
// The oldest frame goes first. Never a slot the engine has already, a frame without a number, or the last one with a number.
static inline uint32_t nextSlot(const Ring &r) {
    uint32_t busy = r.taken;
    for (uint32_t i = 0u; i < r.queued; ++i) busy |= 1u << r.order[i];
    uint32_t best = kNoSlot;
    for (uint32_t b = 0u; b < kSlots; ++b) {
        if ((busy & (1u << b)) != 0u || (r.seq[b] != 0u && r.seq[b] == r.newest)) continue;
        if (best == kNoSlot || r.seq[b] < r.seq[best]) best = b;
    }
    return best;
}

// port.give(slot) marks the slot and writes its address. False: no slot is free until publish().
template <class Port>
static inline bool giveOne(Ring *r, Port &port) {
    const uint32_t b = nextSlot(*r);
    if (b == kNoSlot) return false;
    r->seq[b] = 0u;
    r->order[r->queued++] = static_cast<uint8_t>(b);
    port.give(b);
    return true;
}

template <class Port>
static inline void fill(Ring *r, Port &port) {
    while (r->queued < kDepth + (r->doubt ? 1u : 0u) && giveOne(r, port)) {}
}

static inline void dropFirst(Ring *r, uint32_t n) {
    for (uint32_t i = n; i < r->queued; ++i) r->order[i - n] = r->order[i];
    r->queued -= n;
    r->doubt = false;
}

// ---- What has happened ----
enum Found : uint32_t {
    kNothing,
    kFrames,      // one or more, the oldest first; each gets its number from publish()
    kTorn,        // a report, but no slot was written to its end
    kRestarted,   // the sensor sends frames and none arrived: the engine had no address left and got new ones
    kWaiting,     // the same, but it says that it still has some. All new ones would come behind the old ones, and from then on it
                  // would write to other slots than we think. It gets one more, and the old ones still count: whichever it takes
                  // first, the order is right. So the pictures also come back if it has none left and says something else.
    kSilent,      // the sensor sends nothing. The engine keeps its addresses.
};
struct Turn {
    Found    found;
    uint32_t frames;
    uint8_t  slot[kSlots];
    uint32_t torn;        // frames that did not arrive whole
    bool     unreported;  // found without a report
};

constexpr uint64_t kEchoNs = 1000000u;   // a report so soon after a frame, or after the start, says nothing new
constexpr uint32_t kFirstRestarts = 6u;  // for a camera that has not sent a frame yet
constexpr uint32_t kWaitsMost = 40u;     // about 5 s: then all addresses are new

// A frame that is late by a quarter of its time is looked for without a report.
static inline uint64_t lookAfterNs(uint64_t frameNs) { return frameNs + frameNs / 4u; }

// Not before three frames are missing, also when they are longer than usual. One that is only late must not be answered with
// new addresses.
static inline uint64_t restartAfterNs(uint64_t frameNs, bool first) {
    const uint64_t least = first ? 500000000u : 120000000u;
    return 3u * frameNs > least ? 3u * frameNs : least;
}

// Once a millisecond, or when the engine has reported a frame. `sofs`: frames the sensor has begun so far. `port`:
//   whole(slot)   the marks at both ends are gone
//   give(slot)    see fill()
//   look()        no frame for a while: what the engine says, for the log, before anything is done about it
template <class Port>
static inline Turn turn(Ring *r, Port &port, bool reported, uint32_t sofs, uint64_t now, uint64_t frameNs) {
    Turn t = {};
    const uint64_t idle = now > r->lastNs ? now - r->lastNs : 0u;
    if (!reported && idle < lookAfterNs(frameNs)) return t;

    uint32_t passed = 0u;   // the engine is through with the slots up to the last whole one
    for (uint32_t i = 0u; i < r->queued; ++i) {
        const uint8_t b = r->order[i];
        if (!port.whole(b)) continue;
        t.slot[t.frames++] = b;
        r->taken |= 1u << b;
        passed = i + 1u;
    }
    if (t.frames != 0u) {
        t.found = kFrames;
        t.torn = r->waits == 0u ? passed - t.frames : 0u;     // after a standstill it had lost them, and there were no frames
        if (t.torn != 0u && r->doubt && t.slot[0] != r->order[0]) --t.torn;   // it was counted when it was reported
        r->waits = 0u;
        t.unreported = !reported;
        r->early = !reported || t.frames > 1u;
        dropFirst(r, passed);
    } else if (reported) {
        if (r->early || idle < kEchoNs) {
            r->early = false;
            return t;
        }
        t.found = kTorn;
        t.torn = 1u;
        if (r->doubt) dropFirst(r, 1u);   // a second one: the first is gone for certain
        r->doubt = r->queued != 0u;
    } else {
        const bool first = r->newest == 0u;
        if (idle < restartAfterNs(frameNs, first)) return t;
        port.look();
        const bool none = r->waits >= kWaitsMost;   // not when a register says so: the front camera's says 0 while the engine has addresses
        if (sofs == r->sofs) {
            t.found = kSilent;
        } else if (none) {
            if (first && r->restarts >= kFirstRestarts) return t;
            t.found = kRestarted;
            ++r->restarts;
            r->waits = 0u;
            dropFirst(r, r->queued);
        } else {
            t.found = kWaiting;
            ++r->waits;
            (void)giveOne(r, port);
        }
    }
    // Without a report, the time counts from the end of the frame and not from when it was found, or every one is found later.
    const uint64_t due = r->lastNs + t.frames * frameNs;
    r->lastNs = t.unreported && due < now ? due : now;
    r->sofs = sofs;
    fill(r, port);
    return t;
}

// How long the thread may sleep if it waits for the interrupt of the receiver and none comes: until turn() looks for the
// frame without a report, and then in steps, until frames come again.
constexpr uint32_t kStepMs = 8u;
static inline uint32_t restMs(const Ring &r, uint64_t now, uint64_t frameNs) {
    const uint64_t look = r.lastNs + lookAfterNs(frameNs);
    return now >= look ? kStepMs : static_cast<uint32_t>((look - now + 999999u) / 1000000u);
}

// The frame gets its number and belongs to the readers. fill() after it: the slot of an older one is free now.
static inline uint64_t publish(Ring *r, uint32_t slot, uint64_t at) {
    r->taken &= ~(1u << slot);
    r->at[slot] = at;
    r->seq[slot] = ++r->newest;
    return r->newest;
}

// ---- Readers ----
struct Frame { uint64_t seq, at; uint32_t slot; };   // seq 0: nothing new

// The first frame after `last` that is still there. The engine gets a slot again when the second frame after it has ended;
// a reader needs most of a frame time before that. Who is later than that, or has read nothing yet, gets the last one.
// (`at` is too late when the thread was, and the reader then has that much less.)
static inline Frame frameAfter(const Ring &r, uint64_t last, uint64_t now, uint64_t frameNs) {
    Frame f = { 0u, 0u, 0u };
    if (r.newest <= last) return f;
    for (uint32_t b = 0u; b < kSlots; ++b) {
        const uint64_t seq = r.seq[b];
        if (seq <= last) continue;
        const bool stays = last != 0u && now + frameNs * 3u / 4u < r.at[b] + 2u * frameNs;
        if (seq != r.newest && !stays) continue;
        if (f.seq == 0u || seq < f.seq) f = { seq, r.at[b], b };
    }
    return f;
}

} // namespace opd2515_cam_ring

#endif // OPD2515_CAMERA_RING_H
