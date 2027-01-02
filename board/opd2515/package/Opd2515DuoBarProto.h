// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency geometry, touch-routing, and shared-memory ABI helpers for the
// OPD2515 hardware Duo camera-side vertical status bar (BOE XN254 1680x2520 OLED).
//
// Physical panel coordinates:
//   - Native portrait 0 deg: 1680 (width, px=0..1679) x 2520 (height, py=0..2519).
//   - Front camera sits on the physical top bezel (py = 0).
//   - In landscape 270 deg (CCW): py = 0 is the logical LEFT edge.
//   - In landscape 90 deg  (CW):  py = 0 is the logical RIGHT edge.
//
// Reserving physical top `barPx` rows (y = 0 .. barPx-1, e.g. 120 px = 48 pt @ 2.5x)
// leaves a clean main display of `1680 x (2520 - barPx)` (e.g. 1680 x 2400 = 960x672 pt @ 2.5x),
// while the reserved camera-side strip is driven by DPU 13.0 DMA2/DMA3 on LM0/LM1 Stage 1.
#ifndef OPD2515_DUO_BAR_PROTO_H
#define OPD2515_DUO_BAR_PROTO_H

#include <stdint.h>

namespace opd2515_duo {

constexpr uint32_t kPanelFullW      = 1680u;
constexpr uint32_t kPanelFullH      = 2520u;
constexpr uint32_t kMinBarPx        = 64u;
constexpr uint32_t kMaxBarPx        = 240u;
constexpr uint32_t kDefaultBarPx    = 120u; // 48.0 pt @ 2.5x -> main display 1680x2400 (960x672 pt @ 2.5x)

// S2/S3 Shared-Memory & IOUserClient ABI (shared by kernel, OPDTouchControl, and host tests)
constexpr const char *kDuoBarServiceName = "Opd2515DuoBarService";
constexpr uint32_t kDuoPixelStride       = kPanelFullW * 4u; // 6720 B (BGRA8888 / XRGB8888)
constexpr uint32_t kDuoBufSlotBytes      = 0x100000u;        // 1 MiB per ping-pong buffer (256 x 4 KiB pages)
constexpr uint32_t kDuoBufCount          = 2u;
constexpr uint32_t kDuoPixelTotalBytes   = kDuoBufCount * kDuoBufSlotBytes; // 2 MiB (1 SMMU L3 page)

constexpr uint32_t kDuoMemPixels         = 0u; // clientMemoryForType(0): 2 MiB pixel double-buffer
constexpr uint32_t kDuoMemTouchRing      = 1u; // clientMemoryForType(1): 4 KiB DuoBarTouchRing

constexpr uint32_t kDuoSelGetInfo        = 0u; // out[6]: barPx, panelW, panelH, stride, buf0Off, buf1Off
constexpr uint32_t kDuoSelPresent        = 1u; // in[2]: bufIdx, enabled -> out[3]: hwActive, flips, faults
constexpr uint32_t kDuoSelGetStats       = 2u; // out[6]: hwActive, flips, faults, touchSeq, lm0PipeSel, ctl0FetchAct

constexpr uint32_t kDuoSelLayoutReady = 4u; // current client only, busy until display latch
constexpr uint32_t kDuoSelReadTouch = 3u; // in: last consumed sequence, out: snapshot under service lock
constexpr uint32_t kDuoTouchMagic        = 0x44554f54u; // 'DUOT'
constexpr uint32_t kDuoTouchVersion      = 1u;
constexpr uint32_t kDuoTouchRingCap      = 32u;
constexpr uint32_t kDuoMaxTouchContacts  = 4u;
constexpr uint32_t kDuoNotifyMsgId       = 0x44554f54u; // 'DUOT' Mach msg msgh_id

struct DuoBarTouchContact {
    int32_t  id;
    int32_t  px;       // physical panel X [0..1679]
    int32_t  py;       // physical panel Y [0..barPx-1]
    uint32_t reserved;
};

struct DuoBarTouchFrame {
    uint64_t seq;
    uint64_t timestampUs;
    uint32_t count;    // 0 = all fingers lifted from Duo bar; 1..4 = active contacts
    uint32_t barPx;
    DuoBarTouchContact contacts[kDuoMaxTouchContacts];
};

struct DuoBarTouchRing {
    uint32_t magic;    // kDuoTouchMagic
    uint32_t version;  // kDuoTouchVersion
    uint32_t writeSeq; // monotonically incremented by kernel after writing frames[seq % 32]
    uint32_t dropped;
    DuoBarTouchFrame frames[kDuoTouchRingCap];
};

static_assert(sizeof(DuoBarTouchContact) == 16u, "DuoBarTouchContact layout");
static_assert(sizeof(DuoBarTouchFrame) == 88u, "DuoBarTouchFrame layout");
static_assert(sizeof(DuoBarTouchRing) <= 4096u, "DuoBarTouchRing must fit in one 4 KiB page");

struct PanelSplit {
    uint32_t panelW;
    uint32_t panelH;
    uint32_t barPx;     // 0 when disabled
    uint32_t mainW;     // == panelW
    uint32_t mainH;     // == panelH - barPx
    uint32_t mainOutY;  // == barPx (DPU VIG0/VIG1 REC0 OUT_XY.y)
};

// Sanitize boot-arg `duo-bar-px`:
// - 0 disables the feature completely (zero behavior change).
// - Must be a multiple of 8 px in [kMinBarPx, kMaxBarPx] and only applies to 1680x2520.
static inline uint32_t sanitizeDuoBarPx(uint32_t rawBarPx, uint32_t panelW, uint32_t panelH) {
    if (panelW != kPanelFullW || panelH != kPanelFullH) return 0u;
    if (rawBarPx < kMinBarPx || rawBarPx > kMaxBarPx) return 0u;
    if ((rawBarPx & 7u) != 0u) return 0u;
    // Ensure one bar frame fits inside a single ping-pong buffer slot.
    if (static_cast<uint64_t>(panelW) * rawBarPx * 4ULL > kDuoBufSlotBytes) return 0u;
    return rawBarPx;
}

static inline PanelSplit computePanelSplit(uint32_t panelW, uint32_t panelH, uint32_t rawBarPx) {
    const uint32_t bar = sanitizeDuoBarPx(rawBarPx, panelW, panelH);
    PanelSplit s = {};
    s.panelW   = panelW;
    s.panelH   = panelH;
    s.barPx    = bar;
    s.mainW    = panelW;
    s.mainH    = (panelH > bar) ? (panelH - bar) : panelH;
    s.mainOutY = bar;
    return s;
}

// Map a raw physical touch Y coordinate [0..panelH-1] into the HID Digitizer logical range
// [0..panelH-1] representing the cropped main display [barPx..panelH-1].
// Returns false when the contact lies inside the reserved Duo bar (py < barPx).
static inline bool mapTouchYToMainScreen(int32_t rawPy, uint32_t barPx, uint32_t panelH, int32_t &outHidY) {
    if (barPx == 0u || barPx >= panelH) {
        outHidY = rawPy;
        return true;
    }
    if (rawPy < static_cast<int32_t>(barPx)) {
        return false;
    }
    const int64_t maxY = static_cast<int64_t>(panelH - 1u);
    int64_t relY = static_cast<int64_t>(rawPy) - static_cast<int64_t>(barPx);
    const int64_t span = static_cast<int64_t>(panelH - barPx - 1u);
    if (span <= 0) {
        outHidY = 0;
        return true;
    }
    if (relY > span) relY = span;
    int64_t scaled = (relY * maxY + (span / 2)) / span;
    if (scaled < 0) scaled = 0;
    if (scaled > maxY) scaled = maxY;
    outHidY = static_cast<int32_t>(scaled);
    return true;
}

// The pen uses 16 units per physical pixel. Scale the native report once,
// then derive its optional direct-touch mirror from the same coordinates.
static inline bool mapPenY(uint16_t &y, uint32_t barPx) {
    int32_t mapped = 0;
    const bool inside = mapTouchYToMainScreen(y, barPx * 16u, kPanelFullH * 16u, mapped);
    y = inside ? static_cast<uint16_t>(mapped) : 0u;
    return inside;
}

constexpr uint32_t kCancelTouch = 0xffffffffu;

// A sampled frame may cancel individual slots and still report other fingers.
// A reset has no second event, in particular no zero-contact release.
// cancelBefore handles a deferred reset/sleep cancellation right before the
// first sample after recovery.
template <typename Push>
static inline void dispatchBarTouch(uint32_t contacts, uint32_t cancelMask, bool cancelOnly,
                                    Push push, bool cancelBefore = false) {
    if (cancelOnly || cancelBefore || cancelMask) push(kCancelTouch);
    if (!cancelOnly) push(contacts);
}

// Record physical ownership before compacting a frame. Once a finger crosses
// the split it is cancelled on both sides until its hardware ID disappears.
struct RegionContacts {
    uint32_t main = 0;
    uint32_t strip = 0;
    uint32_t blocked = 0;

    void reject(uint32_t contacts) {
        main = strip = 0;
        blocked = contacts;
    }

    uint32_t advance(uint32_t desktop, uint32_t bar, uint32_t cancelled) {
        const uint32_t crossed = (main & bar) | (strip & desktop);
        blocked = (blocked | crossed | cancelled) & (desktop | bar);
        main = desktop;
        strip = bar;
        return crossed | cancelled;
    }
};

// The GOP contains the physical strip before row zero of the desktop.
static inline uint64_t snapshotOffset(uint32_t width, uint32_t height, uint32_t stride) {
    if (width != kPanelFullW || height >= kPanelFullH) return 0;
    return uint64_t(sanitizeDuoBarPx(kPanelFullH - height, width, kPanelFullH)) * stride;
}

// Split a multi-touch contact frame into:
//   - Main-screen contacts (py >= barPx, Y linearly remapped to [0..panelH-1]), returned as count
//   - Duo-bar contacts     (py <  barPx, raw physical px/py), written to barXs/barYs/barIds up to maxBarOut
static inline uint32_t splitTouchFrame(
    uint32_t inCount,
    const int32_t *inXs,
    const int32_t *inYs,
    const int32_t *inIds,
    const int32_t *inWs,
    const uint8_t *inEw,
    const uint8_t *inEh,
    uint32_t barPx,
    uint32_t panelH,
    uint32_t maxMainOut,
    int32_t *outXs,
    int32_t *outYs,
    int32_t *outIds,
    int32_t *outWs,
    uint8_t *outEw,
    uint8_t *outEh,
    uint32_t maxBarOut,
    int32_t *barXs,
    int32_t *barYs,
    int32_t *barIds,
    uint32_t *outBarCount,
    uint32_t blocked = 0u, uint32_t slots = 32u) {
    uint32_t mainOut = 0u;
    uint32_t barOut = 0u;
    uint32_t barTotal = 0u;
    for (uint32_t i = 0u; i < inCount; ++i) {
        if (blocked && inIds && (blocked & (1u << (uint32_t(inIds[i]) % slots)))) continue;
        int32_t mappedY = inYs[i];
        if (!mapTouchYToMainScreen(inYs[i], barPx, panelH, mappedY)) {
            ++barTotal;
            if (barOut < maxBarOut && barXs && barYs) {
                barXs[barOut] = inXs[i];
                barYs[barOut] = inYs[i];
                if (barIds) barIds[barOut] = inIds ? inIds[i] : static_cast<int32_t>(i);
                ++barOut;
            }
            continue;
        }
        if (mainOut >= maxMainOut) continue;
        outXs[mainOut] = inXs[i];
        outYs[mainOut] = mappedY;
        if (outIds && inIds) outIds[mainOut] = inIds[i];
        if (outWs && inWs)   outWs[mainOut]  = inWs[i];
        if (outEw && inEw)   outEw[mainOut]  = inEw[i];
        if (outEh && inEh)   outEh[mainOut]  = inEh[i];
        ++mainOut;
    }
    if (outBarCount) *outBarCount = barTotal;
    return mainOut;
}

// Backwards-compatible wrapper for S1 callers that only need main-screen contacts + bar drop count.
static inline uint32_t filterTouchFrameForMainScreen(
    uint32_t inCount,
    const int32_t *inXs,
    const int32_t *inYs,
    const int32_t *inIds,
    const int32_t *inWs,
    const uint8_t *inEw,
    const uint8_t *inEh,
    uint32_t barPx,
    uint32_t panelH,
    uint32_t maxOut,
    int32_t *outXs,
    int32_t *outYs,
    int32_t *outIds,
    int32_t *outWs,
    uint8_t *outEw,
    uint8_t *outEh,
    uint32_t *outBarContacts) {
    return splitTouchFrame(
        inCount, inXs, inYs, inIds, inWs, inEw, inEh,
        barPx, panelH, maxOut,
        outXs, outYs, outIds, outWs, outEw, outEh,
        0u, nullptr, nullptr, nullptr, outBarContacts);
}

// A cancelled stream cannot become a tap. Ignore all contacts until a clean
// lift, even if the user client is replaced, hidden, or suspended with zero
// samples in between.
struct TouchStream {
    bool down = false;
    bool cancelled = false;
    uint32_t seenHideGen = 0u;

    // Record a sleep or visibility-loss edge even when zero touch samples arrive.
    // Returns true if an active uncancelled press must emit a cancellation frame.
    bool noteHidden(uint32_t hideGen) {
        seenHideGen = hideGen;
        if (down && !cancelled) {
            cancelled = true;
            return true;
        }
        return false;
    }

    // Check whether the hardware bar became invisible at least once since the
    // last observed frame; if so, cancel any active press before handling input.
    bool syncHideGen(uint32_t hideGen) {
        if (hideGen == seenHideGen) return false;
        return noteHidden(hideGen);
    }

    bool advance(uint32_t &count, bool visible = true) {
        if (count == kCancelTouch && !down) return false;
        if (!visible && count) count = 2u; // inhibit a real contact through the next lift
        if (count > 1u) {
            const bool emit = down && !cancelled;
            cancelled = true;
            down = true;
            count = kCancelTouch;
            return emit;
        }
        if (count == 0) {
            const bool emit = down;
            down = cancelled = false;
            return emit;
        }
        down = true;
        return !cancelled;
    }
};

// Synchronize visibility-loss edges before advancing the stream so a same-client
// resume after zero samples during sleep/hide never emits an ordinary lift.
template <typename Emit>
static inline void pushStreamFrame(TouchStream &stream, uint32_t count, bool visible,
                                   uint32_t hideGen, Emit emit) {
    if (stream.syncHideGen(hideGen)) emit(kCancelTouch);
    const bool wasPressed = stream.down && !stream.cancelled;
    if (stream.advance(count, visible)) {
        if (!visible && wasPressed) count = kCancelTouch;
        emit(count);
    }
}

// Called with the ring locked. A gap discards the entire ambiguous batch.
static inline bool nextTouch(const DuoBarTouchRing &ring, uint64_t cursor, DuoBarTouchFrame &frame) {
    const uint32_t latest = ring.writeSeq;
    if (cursor == ~uint64_t(0)) {
        frame = ring.frames[latest % kDuoTouchRingCap];
        return true;
    }
    const uint32_t previous = static_cast<uint32_t>(cursor);
    const uint32_t delta = latest - previous;
    if (!delta) return false;
    const uint32_t next = previous + 1u;
    const auto &slot = ring.frames[next % kDuoTouchRingCap];
    if (delta > kDuoTouchRingCap || slot.seq != next) {
        frame = ring.frames[latest % kDuoTouchRingCap];
        frame.seq = latest;
        frame.contacts[0].reserved = 1u;
    } else {
        frame = slot;
    }
    return true;
}

static inline bool canPresent(uint64_t index, uint64_t enable, bool owner) {
    return index < kDuoBufCount && (enable == 1u || (enable == 0u && owner));
}

static inline void initTouchRing(DuoBarTouchRing *ring) {
    if (!ring) return;
    ring->magic    = kDuoTouchMagic;
    ring->version  = kDuoTouchVersion;
    ring->writeSeq = 0u;
    ring->dropped  = 0u;
    for (uint32_t i = 0u; i < kDuoTouchRingCap; ++i) {
        ring->frames[i].seq         = 0ULL;
        ring->frames[i].timestampUs = 0ULL;
        ring->frames[i].count       = 0u;
        ring->frames[i].barPx       = 0u;
        for (uint32_t c = 0u; c < kDuoMaxTouchContacts; ++c) {
            ring->frames[i].contacts[c] = { 0, 0, 0, 0u };
        }
    }
}

static inline uint32_t writeTouchRingFrame(
    DuoBarTouchRing *ring,
    uint32_t count,
    const int32_t *xs,
    const int32_t *ys,
    const int32_t *ids,
    uint32_t barPx,
    uint64_t timestampUs) {
    if (!ring) return 0u;
    const uint32_t nextSeq = __atomic_load_n(&ring->writeSeq, __ATOMIC_RELAXED) + 1u;
    DuoBarTouchFrame &slot = ring->frames[nextSeq % kDuoTouchRingCap];
    const uint32_t clamped = (count > kDuoMaxTouchContacts) ? kDuoMaxTouchContacts : count;
    const bool cancel = count == kCancelTouch;
    slot.timestampUs = timestampUs;
    slot.count       = clamped;
    slot.barPx       = barPx;
    for (uint32_t i = 0u; i < kDuoMaxTouchContacts; ++i) {
        if (!cancel && i < clamped && xs && ys) {
            slot.contacts[i].id       = ids ? ids[i] : static_cast<int32_t>(i);
            slot.contacts[i].px       = xs[i];
            slot.contacts[i].py       = ys[i];
            slot.contacts[i].reserved = 0u;
        } else {
            slot.contacts[i] = { 0, 0, 0, 0u };
        }
    }
    if (cancel) slot.contacts[0].reserved = 1u;
    slot.seq = nextSeq;
    __atomic_store_n(&ring->writeSeq, nextSeq, __ATOMIC_RELEASE);
    return nextSeq;
}

static inline void resumeTouch(TouchStream &stream, DuoBarTouchRing &ring, uint32_t barPx,
                               uint32_t hideGen = 0u) {
    stream.seenHideGen = hideGen;
    stream.cancelled = stream.down;
    writeTouchRingFrame(&ring, stream.down ? kCancelTouch : 0u, nullptr, nullptr, nullptr, barPx, 0);
}

} // namespace opd2515_duo

#endif // OPD2515_DUO_BAR_PROTO_H
