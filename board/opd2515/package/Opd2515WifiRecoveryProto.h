// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

// MMIO must open before RESUME can be sent. Publish completion separately.
// Only a DONE observed during this SUSPEND makes posting RESUME mandatory.
struct OpdWifiSoc {
    enum State { Awake, Changing, Released, Suspended };
    unsigned state = Awake;
    void publish(State next) { __atomic_store_n(&state, unsigned(next), __ATOMIC_RELEASE); }
    unsigned get() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE); }
    bool done(bool sleep) const {
        const unsigned s = get();
        return sleep ? s == Released || s == Suspended : s == Awake;
    }
};

// Serialized by WifiNet's ioctlLock. The caller owns the actual power switch.
// No stored network identity, credentials or synthetic association state.
struct OpdWifiRecovery {
    enum Phase { Running, RetryPending, Recovering, Offline };
private:
    // Only the worker's retryPending() poll runs outside ioctlLock.
    unsigned phase = Running;
    void transition(Phase next) { __atomic_store_n(&phase, unsigned(next), __ATOMIC_RELEASE); }
public:
    bool retryPending() const { return __atomic_load_n(&phase, __ATOMIC_ACQUIRE) == RetryPending; }
    bool offline() const { return phase == Offline; }
    uint32_t epoch = 0, intent = 0, cached = 0;
    bool cancelled = false;
    bool tell = true;    // macOS hears when a restart begins, not only when it is over (`s6 wifi rejoin 0`: as before)
    bool gone = false;   // the last word was "driver gone": it has to be taken back
    enum { Awake, Sleeping, Waking } sleep = Awake;

    bool transient() const { return phase == Recovering || retryPending(); }
    bool powerOn(bool power, bool rawOn) const {
        return power && phase != Offline && (rawOn || transient());
    }
    bool acceptsRequests(bool power) const { return power && phase == Running && sleep == Awake; }
    int associateError(bool power) const { return acceptsRequests(power) ? 0 : ENETDOWN; }
    bool allowOpen(bool power) const { return acceptsRequests(power) && !cancelled; }
    static bool dataReady(bool recovering, bool dp, bool ringFault) {
        return !recovering && dp && !ringFault;
    }

    void invalidateCached() { ++cached; }
    uint32_t scheduleCached() { return ++cached; }
    bool completeCached(uint32_t ticket) {
        if (ticket != cached || transient() || phase == Offline) return false;
        invalidateCached();
        return true;
    }

    void setPower(bool on) {
        if (!on || cancelled || offline()) ++intent;
        cancelled = !on;
        // Only explicit power-on / serial retry can re-arm an exhausted SSR.
        if (on && offline()) transition(RetryPending);
        if (!on && retryPending()) transition(Offline);
    }
    // PM, a late worker and recovery share one notification. A failed
    // recovery stays offline until an explicit user request.
    bool finishWake(bool ready, bool power, bool &linkSuppressed) {
        if (sleep != Waking || transient() || (!ready && !offline())) return false;
        sleep = Awake;
        if (!allowOpen(power)) return false;
        linkSuppressed = false;
        return true;
    }
    void disconnect() { ++intent; cancelled = true; }
    // A restart begins: does airportd hear of it now? Not while the system sleeps, and not if the network was left before.
    bool sayGone(bool power, bool attached, bool sleeping) const {
        return tell && attached && !sleeping && power && !cancelled && !gone;
    }
    uint32_t selectNetwork() { return ++intent; }

    uint32_t begin() {
        transition(Recovering);
        ++intent; // invalidate an association that dropped ioctlLock for teardown
        invalidateCached();
        return ++epoch;
    }
    bool current(uint32_t generation) const { return phase == Recovering && generation == epoch; }
    bool finish(uint32_t generation, bool ready, bool power, bool &linkSuppressed) {
        if (!current(generation)) return false;
        transition(ready ? Running : Offline);
        if (!allowOpen(power)) return ready && gone;
        linkSuppressed = false;
        return true;
    }
};

template <typename Available, typename Power>
void opdWifiNotify(bool announce, bool ready, Available available, Power changed) {
    if (announce || !ready) {
        available(ready);
        changed();
    }
}

// Called with the configuration queue locked, before clearing the vdev state.
// The normal worker consumes the latest configure request after recovery.
inline bool opdWifiResumeAwdl(bool pending, bool want) {
    // The old radio can already be down during START or in-place repair.
    return pending || want;
}

// AWDL has to stop: Wi-Fi goes off or the system goes to sleep. During a WPSS restart no AWDL interface is up, but
// opdWifiResumeAwdl() may have queued its start, so the stop always goes to the configure slot, where the latest request
// wins. Returns whether there is an interface to wait for.
template <typename Configure>
bool opdAwdlQuiesce(bool up, Configure configure) {
    configure(0, 0u);
    return up;
}

inline bool opdWifiReady(bool mission, bool wmi, bool htt, bool dp, bool vdev, bool ringFault, bool fatal) {
    return mission && wmi && htt && dp && vdev && !ringFault && !fatal;
}

template <typename Attempt>
bool opdWifiRetry(Attempt attempt) {
    return attempt(0u) || attempt(1u);
}
