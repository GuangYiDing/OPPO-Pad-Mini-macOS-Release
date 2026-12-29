// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sleep policy shared with tests/npu_sleep_host_test.cpp. Begin and resume are
// serialized by the platform lock; the rproc worker completes the probe.
#pragma once
#include <stdint.h>

namespace opd_npu {
struct Power {
    enum : uint32_t { Awake, Stopping, Resting, Checking, Lost, Mask = 7u };
    uint32_t state;

    uint32_t load() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE); }
    bool admitsCommand(uint32_t queued) const { return (queued & Mask) == Awake && queued == load(); }
    bool accepts() const { return (load() & Mask) == Awake; }
    bool lost() const { return (load() & Mask) == Lost; }
    bool permits(bool release) const {
        const auto phase = load() & Mask;
        return phase == Awake || (phase == Stopping && release);
    }
    bool begin() {
        const auto old = load();
        if ((old & Mask) != Awake && (old & Mask) != Checking) return false;
        __atomic_store_n(&state, ((old & ~Mask) + Mask + 1u) | Stopping, __ATOMIC_RELEASE);
        return true;
    }
    template<class Cancel, class Close, class Votes>
    uint32_t drain(Cancel cancel, Close close, Votes votes) {
        cancel();
        close();
        const uint32_t pending = votes();
        __atomic_store_n(&state, (load() & ~Mask) | Resting, __ATOMIC_RELEASE);
        return pending;
    }
    uint32_t resume() {
        const auto old = load();
        if ((old & Mask) != Resting) return 0;
        const auto ticket = (old & ~Mask) | Checking;
        __atomic_store_n(&state, ticket, __ATOMIC_RELEASE);
        return ticket;
    }
    bool checked(uint32_t ticket, bool up) {
        if ((ticket & Mask) != Checking || ticket != load()) return false;
        __atomic_store_n(&state, (ticket & ~Mask) | (up ? Awake : Lost), __ATOMIC_RELEASE);
        return true;
    }
};

// Cancelled waiters can be descheduled across sleep and a fresh open.
template<class T>
bool detachIfCurrent(T *&slot, T *call) {
    if (slot != call) return false;
    slot = nullptr;
    return true;
}

template<class Release, class Revoke>
void closeInOrder(Release release, Revoke revoke) {
    release();
    revoke(); // even when RELEASE timed out: FAULT fence or quarantine
}

// Only the blocked foreground caller spends a spin budget. A long call or
// timeout disables spinning until another short reply has actually arrived.
struct Spin {
    uint32_t us;
    uint32_t budget(bool foreground) const { return foreground ? us : 0; }
    void sample(uint32_t elapsed) {
        us = !elapsed || elapsed > 48 ? 0 : elapsed > 40 ? 48 : elapsed + 8;
    }
};
} // namespace opd_npu

void opd_npu_platform_sleep(bool sleeping);
