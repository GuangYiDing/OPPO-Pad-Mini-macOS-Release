// SPDX-License-Identifier: BSD-2-Clause-Patent
// CDSP cold-start transaction. Only the rproc worker sends QMP or votes.
#pragma once
#include <stdint.h>
#include "qcom/QcomScm.h"

namespace opd2515_cdsp {
inline bool startWindow(uint64_t uptimeNs, bool screenOff, bool scanning, bool backlight) {
    return uptimeNs >= 90000000000ULL && !screenOff && scanning && backlight;
}

// The shared CE0 count tracks software references. Losing the last-release
// acknowledgement must not make a retry decrement another owner's reference.
inline bool ce0NeedsWrite(uint32_t &refs, bool up, bool retry = false) {
    if (retry) return refs == 0;
    if (up) return refs++ == 0;
    return refs && --refs == 0;
}

enum class Vote : uint32_t { Load = 1, Ce0 = 2, Bus = 4, Rails = 8 };
enum class Result { Skipped, Unconfirmed, Confirmed };

// An EBUSY return did not enter the image service. Other failures can
// leave an initialized or partially reset image, so never retry those.
struct PasGate {
    bool (*admit)();
    bool &attempted;

    void completed(int64_t x0) const {
        if (x0 != QCOM_SCM_V2_EBUSY) attempted = true;
    }
};

struct RailRelease {
    bool pairPending;
    template<class Pair, class Memory>
    Result drop(bool wpssHeld, Pair pair, Memory memory) {
        if (pairPending) {
            // WPSS and CDSP write the same CX vote on the rproc worker.
            if (wpssHeld || pair()) return Result::Unconfirmed;
            pairPending = false;
        }
        return memory() ? Result::Unconfirmed : Result::Confirmed;
    }
};

struct ColdStart {
    uint32_t pending;
    bool attempted, running, ceRetry;
    RailRelease rails;

    bool proxiesReleased() const { return !(pending & ~uint32_t(Vote::Load)); }

    template<class Admit, class Set>
    bool acquire(Admit admit, Set set) {
        if (pending || attempted) return false;
        constexpr Vote order[] = {Vote::Load, Vote::Ce0, Vote::Bus, Vote::Rails};
        for (Vote v : order) {
            if (!admit()) return false;
            const Result result = set(v, true);
            if (result == Result::Skipped) return false;
            pending |= uint32_t(v); // a timed-out write can still have reached hardware
            if (result != Result::Confirmed) return false;
        }
        return admit();
    }

    // Handover returns only temporary votes. Failed startup additionally
    // retracts load_state. Limit cleanup to two passes, skipping confirmed drops.
    template<class Set>
    bool release(bool rollback, Set set) {
        constexpr Vote order[] = {Vote::Rails, Vote::Bus, Vote::Ce0, Vote::Load};
        for (unsigned pass = 0; pass < 2; ++pass) {
            for (Vote v : order) {
                if (!(pending & uint32_t(v)) || (v == Vote::Load && !rollback)) continue;
                const Result result = set(v, false);
                if (v == Vote::Ce0) ceRetry = result == Result::Unconfirmed;
                if (result == Result::Confirmed) pending &= ~uint32_t(v);
            }
            if (rollback ? !pending : proxiesReleased()) return true;
        }
        return false;
    }

    // A running firmware owns its load_state notification, not a proxy vote.
    bool commit(bool linked) {
        if (!linked || !attempted || pending != uint32_t(Vote::Load)) return false;
        pending = 0;
        running = true;
        return true;
    }
};
} // namespace opd2515_cdsp
