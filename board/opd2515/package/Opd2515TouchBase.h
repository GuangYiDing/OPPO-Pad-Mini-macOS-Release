// SPDX-License-Identifier: BSD-2-Clause-Patent
// The baseline of the touch panel: what every cell reads while nobody touches the glass. This controller hands over raw values, so the driver measures
// it: 40 frames for the converter to settle, then the mean of 16. A finger that lies on the glass meanwhile becomes part of it. After it has gone the
// spot reads the other way round, a new finger there is not seen, and the slow adaptation, which waits for a calm panel, stands still everywhere.
//
// OPPO's touch service knows the same trouble. Among its reasons to take a baseline anew are "negative finger" (a spot that reads the wrong way round)
// and "bumpiness" (a baseline is smooth, a finger is a bump). Only the names were read there; the rules and numbers here are ours:
//  1. While it is measured, the frames are compared among themselves: a finger that comes ends the measuring with what was there before it, one that
//     leaves begins it again.
//  2. A finger that lay still all the time shows only when it leaves. So for two minutes after the measuring a spot that reads the wrong way round for
//     a second, while nothing touches the glass, is taken over.
//  3. A drop of water reads the wrong way round too, and wiped off it would leave a finger that is none. So what was there before a spot was taken over
//     is kept, and when the whole panel has looked like that again for two seconds, it is taken back.
//
// No kernel dependency: tests/touch_base_host_test.cpp builds this file.
#pragma once
#include "Opd2515TouchHbp.h"

namespace opd2515_touch {

// How far a cell may be off. What is less disappears by itself: the slow adaptation runs while everything is below half the threshold.
constexpr int32_t bumpLimit(int32_t thresh) { return thresh >= 120 ? 60 : thresh <= 60 ? 30 : thresh / 2; }

struct Bump { int32_t low = 0, high = 0; };
// The highest and the lowest cell of a difference, without what whole rows and columns have in common.
inline Bump bumpOf(HbpEngineState &st, int32_t *d, uint32_t rows, uint32_t cols) {
    const uint32_t mode = st.cfg.cmrMode;
    if (mode < 2u) st.cfg.cmrMode = 2u;
    hbpApplyMaskedCmr(st, d, rows, cols);
    st.cfg.cmrMode = mode;
    Bump b;
    for (uint32_t i = 0u; i < rows * cols; ++i) {
        if (d[i] > b.high) b.high = d[i];
        if (-d[i] > b.low) b.low = -d[i];
    }
    return b;
}

template <uint32_t N> struct PanelBaseline {
    static constexpr uint32_t kWarm = 40u, kGroup = 4u, kGroups = 4u;   // frames; four at a time are looked at together, their noise is half as strong
    static constexpr uint32_t kRestarts = 6u;       // fingers that leave meanwhile: at most this often from the start, touch has to come
    static constexpr uint32_t kDoubtMs = 120000u, kWrongMs = 1000u;
    static constexpr uint32_t kHealFrames = 40u;    // at an eighth of the way each: what is left after them is less than one count of 200
    static constexpr uint32_t kLookMs = 100u, kLooks = 20u;
    static constexpr uint32_t kGapMs = 300u;        // no frames for so long (a pen, a dark screen): nobody knows what happened meanwhile

    int32_t  fp[N] = {};        // sixteenths of a count
    bool     ready = false;
    uint32_t left = 0u, came = 0u;      // in this measuring: begun again, ended early
    uint32_t healed = 0u, back = 0u;    // spots taken over, and taken back

    // From the start: nothing on the glass is known any more.
    void measure() {
        ready = kept = false;
        frames = restarts = left = came = healFrames = looks = 0u;
        clear();
    }
    // While !ready: one frame, N times 16 bit. sign: a finger lowers the values (-1) or raises them (1), 0: not known. work: N cells to calculate in.
    // True: the baseline is there.
    bool frame(const uint8_t *cells, int32_t sign, HbpEngineState &st, int32_t *work, uint32_t rows, uint32_t cols, uint32_t nowMs) {
        ++frames;
        if (frames <= kWarm) return false;
        for (uint32_t i = 0u; i < N; ++i) group[i] += value(cells, i);
        if ((frames - kWarm) % kGroup != 0u) return false;
        uint32_t groups = (frames - kWarm) / kGroup;
        bool enough = groups == kGroups;
        if (groups > 1u && restarts < kRestarts) {
            const int32_t limit = bumpLimit(st.cfg.thresh);
            for (uint32_t i = 0u; i < N; ++i) work[i] = (group[i] - before[i]) / static_cast<int32_t>(kGroup);
            const Bump b = bumpOf(st, work, rows, cols);
            if (b.low >= limit || b.high >= limit) {
                const bool comes = sign < 0 ? b.high * 2 < limit : sign > 0 && b.low * 2 < limit;
                if (!comes) {       // it leaves, or this is noise, which goes about as far both ways: that wants all 16 frames
                    ++left;
                    ++restarts;
                    frames = kWarm;
                    clear();
                    return false;
                }
                ++came;
                --groups;
                enough = true;
                for (int32_t &g : group) g = 0;
            }
        }
        for (uint32_t i = 0u; i < N; ++i) {
            if (groups == 1u && !enough) before[i] = group[i];
            fp[i] += group[i];
            group[i] = 0;
        }
        if (!enough) return false;
        for (int32_t &v : fp) v = v / static_cast<int32_t>(groups * kGroup) * 16;
        ready = true;
        wrong = false;
        doubt = true;
        doubtMs = nowMs;
        return true;
    }

    // While ready, for every frame, after the common mode. sign: as above. contact: the frame before had one. mine, other: the strongest cell on the
    // finger's side and on the other. st: its work areas are used.
    void follow(const uint8_t *cells, int32_t sign, bool contact, bool pen, int32_t mine, int32_t other, HbpEngineState &st, uint32_t rows, uint32_t cols,
                uint32_t nowMs) {
        const int32_t half = st.cfg.thresh / 2;
        if (nowMs - seenMs > kGapMs) { wrong = false; looks = 0u; }
        seenMs = nowMs;
        if (heals(cells, sign != 0 && !contact && !pen && mine < half, other >= half, st, nowMs)) {
            looks = 0u;
            for (uint32_t i = 0u; i < N; ++i) fp[i] += ((value(cells, i) << 4) - fp[i]) >> 3;
            return;
        }
        if (mine >= half || other >= half) {
            if (!kept || pen) looks = 0u;
            else if (nowMs - lookMs >= kLookMs) takeBack(cells, st, rows, cols, nowMs);
            return;
        }
        looks = 0u;
        for (uint32_t i = 0u; i < N; ++i) {     // the panel is calm: slowly after it, as it gets warm
            const int32_t d = ((value(cells, i) << 4) - fp[i]) >> 6;
            fp[i] += d;
            if (kept) before[i] += d;
        }
    }

private:
    uint32_t frames = 0u, restarts = 0u, healFrames = 0u, looks = 0u;
    int32_t  group[N] = {};
    int32_t  before[N] = {};    // while it is measured: the first four frames, added up. Later: what the cells were before a spot was taken over, as fp.
    uint8_t  was[N] = {};
    bool     doubt = false, wrong = false, kept = false;
    uint32_t doubtMs = 0u, wrongMs = 0u, seenMs = 0u, lookMs = 0u;

    static int32_t value(const uint8_t *cells, uint32_t i) { return cells[2u * i] | static_cast<int32_t>(cells[2u * i + 1u]) << 8; }
    void clear() { for (uint32_t i = 0u; i < N; ++i) fp[i] = group[i] = 0; }

    // True: this frame belongs to a spot that is being taken over.
    bool heals(const uint8_t *cells, bool untouched, bool reads, HbpEngineState &st, uint32_t nowMs) {
        if (doubt && nowMs - doubtMs >= kDoubtMs) doubt = false;
        if (!untouched || !reads || !doubt) wrong = false;
        else if (!wrong) { wrong = true; wrongMs = nowMs; }
        if (!untouched) return false;
        if (healFrames == 0u) {
            if (!wrong || nowMs - wrongMs < kWrongMs) return false;
            const int32_t much = bumpLimit(st.cfg.thresh) * 8;      // half of it, in sixteenths
            for (uint32_t i = 0u; i < N; ++i) {     // a cell that stays as it is keeps what is known of it from an earlier spot
                const int32_t d = (value(cells, i) << 4) - fp[i];
                if (!kept || d >= much || d <= -much) before[i] = fp[i];
            }
            kept = true;
            healFrames = kHealFrames;
            ++healed;
        }
        --healFrames;
        return true;
    }

    // Something stands on the panel. Is it only what was taken over, and has gone? Every cell may be as it is known now or as it was before. Something
    // big and flat turns the common mode round: then no single cell can tell, but all of them as they were before can.
    void takeBack(const uint8_t *cells, HbpEngineState &st, uint32_t rows, uint32_t cols, uint32_t nowMs) {
        lookMs = nowMs;
        const int32_t limit = bumpLimit(st.cfg.thresh);
        for (uint32_t i = 0u; i < N; ++i) group[i] = value(cells, i) - (fp[i] >> 4);
        (void)bumpOf(st, group, rows, cols);
        for (uint32_t i = 0u; i < N; ++i) {
            const int32_t d = group[i], e = d - (before[i] - fp[i]) / 16;
            was[i] = (e < 0 ? -e : e) < (d < 0 ? -d : d) ? 1u : 0u;
        }
        for (uint32_t all = 0u; all < 2u; ++all) {
            for (uint32_t i = 0u; i < N; ++i) {
                was[i] |= static_cast<uint8_t>(all);
                group[i] = value(cells, i) - ((was[i] != 0u ? before[i] : fp[i]) >> 4);
            }
            const Bump b = bumpOf(st, group, rows, cols);
            if (b.low >= limit || b.high >= limit) continue;
            if (++looks < kLooks) return;
            for (uint32_t i = 0u; i < N; ++i) {
                if (was[i] == 0u) continue;
                const int32_t v = fp[i];
                fp[i] = before[i];
                before[i] = v;
            }
            looks = 0u;
            ++back;
            return;
        }
        looks = 0u;
    }
};

}  // namespace opd2515_touch
