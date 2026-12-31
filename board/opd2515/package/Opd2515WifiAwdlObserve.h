// SPDX-License-Identifier: BSD-2-Clause-Patent
// AWDL demand and idle eligibility. Only the Wi-Fi worker issues radio commands.
#pragma once
#include "Opd2515AwdlProto.h"
#include "Opd2515WifiAwdlCore.h"
#include "Opd2515WifiAwdlReceipt.h"

namespace opd_awdl_observe {

enum Reason : uint8_t {
    StaDown, AwdlDown, Same, Scan, Join, Keys, Reconnect, Sleep, Recovery, Reply,
    PeerWork, Queued, InFlight, Directed, Unavailable, Invalid, Asquic, Airdrop,
    Browse, Traffic, Recent, Quiet, StaLight
};
constexpr uint32_t bit(Reason r) { return 1u << r; }
// Resident _airdrop._tcp stays registered continuously while an unlocked iOS 26
// device is nearby; treat its 0->1 ADD as a bounded edge hold rather than a
// permanent pause veto.
constexpr uint32_t Held = bit(Asquic) | bit(Browse) | bit(Traffic);

inline bool directed(const uint8_t *dst, const uint8_t *self) {
    return opd2515_awdl::AwdlTarget::valid(dst) && !memcmp(dst, self, 6);
}

// SET 415 may still be awaiting handoff to the Wi-Fi queue. A completed
// presence announcement alone is neither pending work nor traffic.
inline bool pendingHardware(const sheng_awdl_nodes &nodes) {
    for (const auto &p : nodes.node)
        if (p.in_use && p.deferred == SHENG_AWDL_NODE_PENDING_HW) return true;
    return false;
}

// Inspect the stored local SET 120 list, not the filtered on-air template.
// Decode into caller scratch under the ioctl lock. Match whole DNS-SD types,
// never the instance label or record value. A query (01) is a browse request.
inline uint32_t requests(const sheng_awdl_ioctl_state &s, uint8_t *scratch) {
    uint32_t mask = s.peer_traffic_active ? bit(Traffic) : 0;
    const size_t len = s.service_tlvs_len;
    if (len > sizeof(s.service_tlvs)) return mask | bit(Invalid);
    for (size_t off = 0; off < len;) {
        if (len - off < 3) return mask | bit(Invalid);
        const uint8_t *p = s.service_tlvs + off;
        const size_t size = size_t(p[1]) | (size_t(p[2]) << 8);
        off += 3 + size;
        if (off > len) return mask | bit(Invalid);
        // Only an invalid outer boundary prevents finding the next record.
        if (*p == 1 && size) { mask |= bit(Browse); continue; }
        sheng_awdl_svc_rec r;
        if (*p != 2 || sheng_awdl_svc_parse(p + 3, size, &r)) continue;
        if (r.rr != SHENG_AWDL_RR_PTR && r.rr != SHENG_AWDL_RR_SRV && r.rr != SHENG_AWDL_RR_TXT) continue;
        const size_t n = sheng_awdl_svc_expand(r.name, r.name_len, scratch);
        if (n < 2) continue;
        size_t pos = 0;
        while (pos < n - 1 && scratch[pos] && scratch[pos] <= 63) pos += 1u + scratch[pos];
        if (pos != n - 1) continue;
        const size_t skip = r.rr == SHENG_AWDL_RR_PTR ? 0 : 1u + scratch[0];
        const auto *type = reinterpret_cast<const char *>(scratch + skip);
        const size_t left = n - skip;
        // Some requests omit the local domain. Match the exact two service
        // labels after skipping an SRV/TXT instance, allowing only root or .local.
        auto matchType = [&](const char *svc, size_t svcLen) {
            if (left < svcLen + 1u || !sheng_awdl_contains_ci(type, svcLen, svc)) return false;
            const size_t tail = left - svcLen;
            if (tail == 1u) return true;
            constexpr char local[] = "\x05local";
            return tail == sizeof(local) && sheng_awdl_contains_ci(type + svcLen, sizeof(local) - 1u, local);
        };
        constexpr char quic[] = "\x07_asquic\x04_udp";
        constexpr char airdrop[] = "\x08_airdrop\x04_tcp";
        if (matchType(quic, sizeof(quic) - 1u)) mask |= bit(Asquic);
        else if (matchType(airdrop, sizeof(airdrop) - 1u)) mask |= bit(Airdrop);
    }
    return mask;
}

inline opd_awdl_watch::Receipt::Request classifyWake(uint32_t before, uint32_t after, bool syncAdded = false) {
    using R = opd_awdl_watch::Receipt;
    const auto added = after & ~before;
    if (added & bit(Traffic)) return R::Traffic;
    if (added & bit(Asquic)) return R::Asquic;
    if (added & bit(Airdrop)) return R::Airdrop;
    if (added & bit(Browse)) return R::Browse;
    return syncAdded ? R::Sync : R::NoRequest;
}

// Stamp observation (gTxPublishLock barrier), then re-read live receipt state
// so a Pending receipt published during the IOCTL is still cancelled.
template <class Apply, class Record, class Live, class Wake>
inline void observeSet(uint32_t observation, Apply &&apply,
                       Record &&recordStep, Live &&isLive, Wake &&wake) {
    const auto kind = apply();
    if (observation) recordStep();
    if (kind && isLive()) wake(kind);
}

enum Signal : uint8_t { TxData, TxAction, RxData, RxAction, Resolve };

struct Monitor {
    static constexpr uint64_t ActiveMs = 3000, IdleMs = 10000;
    static constexpr uint64_t ProbeMs = opd_awdl_watch::Receipt::Probe / opd_awdl_watch::Receipt::Ms;
    static constexpr uint64_t ProbeQuietMs = opd_awdl_watch::Receipt::ProbeQuiet / opd_awdl_watch::Receipt::Ms;
    static constexpr uint64_t ProbeMaxMs = opd_awdl_watch::Receipt::ProbeMax / opd_awdl_watch::Receipt::Ms;
    static constexpr uint64_t AirdropEdgeMs = opd_awdl_watch::Receipt::AirdropEdge / opd_awdl_watch::Receipt::Ms;
    bool enabled, context, pulse, held, latched, input, sampled, probing;
    bool airdropSeeded, prevAirdrop, probeDataSeen, hardInput, dataInput;
    uint32_t sta, awdl, lastMask, changeSeq;
    uint64_t run, lastPulse, quietFrom, lastSample, probeUpAt, probeCount, probePromos;
    uint64_t airdropHoldUntil, probeLastData;
    uint64_t lastPacket[RxAction + 1];
    uint8_t seen;

    bool airdropActive(uint64_t now) const { return airdropHoldUntil && now < airdropHoldUntil; }

    void start(uint64_t now) {
        memset(this, 0, sizeof(*this));
        enabled = true;
        lastSample = quietFrom = now;
    }
    void stop() { enabled = false; }

    // Only the first packet of a burst needs an early worker poll. During a
    // short timeout Probe, ordinary unicast data (e.g. background _appsvcprepair
    // PairVerify) extends the Probe by ProbeQuietMs instead of immediately
    // forcing a full 30s Hold; sustained traffic past ProbeMaxMs escalates.
    bool note(Signal kind, uint64_t now) {
        if (!enabled) return false;
        const bool isData = (kind == TxData || kind == RxData);
        pulse = input = true;
        lastPulse = now;
        if (probing && isData) {
            probeDataSeen = true;
            probeLastData = now;
            dataInput = true;
        } else {
            if (probing) { probing = false; probeDataSeen = false; ++probePromos; }
            quietFrom = now;
            if (isData) dataInput = true;
            else hardInput = true;
        }
        if (kind == Resolve) return true;
        const auto previous = lastPacket[kind];
        const bool burst = (seen & (1u << kind)) && now >= previous && now - previous < ActiveMs;
        lastPacket[kind] = now;
        seen |= 1u << kind;
        return !burst;
    }

    void changed(uint64_t now, uint32_t before, uint32_t after) {
        if (!enabled) return;
        ++changeSeq;
        const auto heldEdges = (before ^ after) & Held;
        const bool airdropAdded = ((after & ~before) & bit(Airdrop)) != 0;
        const bool airdropDropped = ((before & ~after) & bit(Airdrop)) != 0 && airdropHoldUntil != 0;
        airdropSeeded = true;
        prevAirdrop = (after & bit(Airdrop)) != 0;
        if (!heldEdges && !airdropAdded && !airdropDropped) return;
        if (airdropDropped) {
            airdropHoldUntil = 0;
            quietFrom = now;
            input = true;
            if (!heldEdges && !airdropAdded) return;
        }
        if (probing) { probing = false; probeDataSeen = false; ++probePromos; }
        if (airdropAdded) {
            airdropHoldUntil = now + AirdropEdgeMs;
            pulse = true;
            lastPulse = now;
        }
        if (heldEdges & after) { pulse = true; lastPulse = now; }
        quietFrom = now;
        input = hardInput = true;
    }

    // One sample can have several vetoes. A transient busy slot defers
    // the first eligible instant, but cannot create a second idle episode.
    bool step(uint64_t now, uint32_t staMHz, uint32_t awdlMHz, uint32_t mask,
              uint64_t currentRun = 0, bool fromTimeout = false, uint64_t upAt = 0,
              bool freshSvc = true) {
        if (!enabled) return false;
        if (!staMHz) mask |= bit(StaDown);
        if (!awdlMHz) mask |= bit(AwdlDown);
        if (staMHz && staMHz == awdlMHz) mask |= bit(Same);
        if (freshSvc && !(mask & bit(Unavailable))) {
            const bool hasAirdrop = (mask & bit(Airdrop)) != 0;
            if (!airdropSeeded) {
                airdropSeeded = true;
            } else if (hasAirdrop && !prevAirdrop) {
                airdropHoldUntil = now + AirdropEdgeMs;
                if (probing) { probing = false; probeDataSeen = false; ++probePromos; }
                quietFrom = now;
                hardInput = true;
            } else if (!hasAirdrop && airdropHoldUntil) {
                airdropHoldUntil = 0;
                quietFrom = now;
            }
            prevAirdrop = hasAirdrop;
        }
        mask &= ~bit(Airdrop);
        if (airdropActive(now)) mask |= bit(Airdrop);
        else airdropHoldUntil = 0;

        const bool light = (mask & bit(StaLight)) != 0;
        const bool usable = !(mask & (bit(StaDown) | bit(AwdlDown) | bit(Same) | bit(Sleep) | bit(Recovery)));
        const bool sameContext = sta == staMHz && awdl == awdlMHz && run == currentRun;
        const bool moved = !context || !sameContext;
        const bool resumeEdge = sampled && !context && usable && sameContext && now >= lastSample;
        const bool freshUp = upAt && upAt != probeUpAt;
        if (freshUp) probeUpAt = upAt; // permanently consume this resume on first observation
        if (!usable || now < lastSample || (sampled && moved)) {
            quietFrom = now;
            if (freshUp && resumeEdge && fromTimeout && !light) {
                if (!hardInput && !(mask & (Held | bit(Directed) | bit(Airdrop)))) {
                    probing = true;
                    ++probeCount;
                    if (dataInput || (pulse && now >= lastPulse && now - lastPulse < ProbeQuietMs)) {
                        probeDataSeen = true;
                        probeLastData = lastPulse;
                    } else {
                        probeDataSeen = false;
                        probeLastData = 0;
                    }
                } else {
                    probing = false;
                    probeDataSeen = false;
                    ++probePromos;
                }
            } else {
                probing = false;
                probeDataSeen = false;
                probeLastData = 0;
            }
            latched = held = false;
            if (!(resumeEdge && pulse && now >= lastPulse && now - lastPulse < ActiveMs)) pulse = false;
        }
        sampled = true;
        run = currentRun;
        context = usable;
        sta = staMHz;
        awdl = awdlMHz;
        const bool demand = (mask & (Held | bit(Airdrop))) != 0;
        if (probing && (demand || (mask & bit(Directed)))) {
            probing = false;
            probeDataSeen = false;
            probeLastData = 0;
            ++probePromos;
            quietFrom = now;
        } else if (probing && light) {
            // Exiting heavy STA load ends short Probe cleanly without counting as an AWDL demand promotion.
            probing = false;
            probeDataSeen = false;
            probeLastData = 0;
        }
        if (probing) {
            if (now < quietFrom) quietFrom = now;
            const auto probeElapsed = now - quietFrom;
            if (probeDataSeen) {
                const bool dataRecent = now >= probeLastData && (now - probeLastData) < ProbeQuietMs;
                if (dataRecent) {
                    if (probeElapsed >= ProbeMaxMs) {
                        probing = false;
                        probeDataSeen = false;
                        ++probePromos;
                        quietFrom = now;
                        pulse = true;
                        lastPulse = probeLastData;
                    } else {
                        mask |= bit(Recent);
                    }
                } else if (pulse && (now < lastPulse || now - lastPulse >= ProbeQuietMs)) {
                    pulse = false;
                }
            } else if (pulse && (now < lastPulse || now - lastPulse >= ProbeQuietMs)) {
                pulse = false;
            }
        }
        // Prefer the actual release timestamp, even at the same ms as
        // the previous sample. A snapshot-only release starts at this poll.
        if (!probing && (demand || (held && !input))) quietFrom = now;
        if (input) latched = false;
        input = hardInput = dataInput = false;
        lastSample = now;
        held = demand;
        if (now < quietFrom) quietFrom = now;
        const auto quiet = now - quietFrom;
        if (!probing) {
            if (pulse && (now < lastPulse || now - lastPulse >= ActiveMs)) pulse = false;
            if (pulse) mask |= bit(Recent);
        }
        const uint64_t needIdleMs = probing ? ProbeMs : IdleMs;
        if (quiet < needIdleMs) { mask |= bit(Quiet); latched = false; }
        lastMask = mask;
        if (mask || latched) return false;
        latched = true;
        return true;
    }
};

// Hysteresis gate on en0 STA data throughput so AWDL stays continuously up during
// idle/light use (preserving peer PairVerify/AirDrop reachability) and only yields
// radio airtime during sustained high-throughput STA transfers.
struct StaLoad {
    static constexpr uint64_t WindowMs = 1000, MaxWindowMs = 2500;
    static constexpr uint64_t EnterBps = 3000000, ExitBps = 2000000; // 24 Mbps / 16 Mbps
    static constexpr uint64_t EnterMs = 3000, ExitMs = 2000;
    bool primed, heavy;
    uint32_t joinGen, lastKbps;
    uint64_t lastMs, lastBytes, qualifyingMs;

    void reset() {
        primed = heavy = false;
        lastKbps = 0;
        lastMs = lastBytes = qualifyingMs = 0;
    }

    bool update(uint64_t nowMs, uint64_t bytes, uint32_t gen, bool staUp) {
        if (!staUp) {
            reset();
            joinGen = gen;
            return false;
        }
        if (!primed || gen != joinGen || nowMs < lastMs || bytes < lastBytes ||
            nowMs - lastMs > MaxWindowMs) {
            primed = true;
            heavy = false;
            joinGen = gen;
            lastMs = nowMs;
            lastBytes = bytes;
            qualifyingMs = 0;
            lastKbps = 0;
            return false;
        }
        const uint64_t dt = nowMs - lastMs;
        if (dt < WindowMs) return heavy;
        const uint64_t dBytes = bytes - lastBytes;
        lastMs = nowMs;
        lastBytes = bytes;
        const uint64_t kbps = dBytes > (UINT64_MAX / 8u) ? UINT32_MAX : (dBytes * 8u) / dt;
        lastKbps = kbps > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(kbps);
        const bool aboveEnter = dBytes > (UINT64_MAX / 1000u) || dBytes * 1000u >= EnterBps * dt;
        const bool belowExit = dBytes <= (UINT64_MAX / 1000u) && dBytes * 1000u < ExitBps * dt;
        if (!heavy) {
            if (aboveEnter) {
                qualifyingMs += WindowMs;
                if (qualifyingMs >= EnterMs) {
                    heavy = true;
                    qualifyingMs = 0;
                }
            } else {
                qualifyingMs = 0;
            }
        } else {
            if (belowExit) {
                qualifyingMs += WindowMs;
                if (qualifyingMs >= ExitMs) {
                    heavy = false;
                    qualifyingMs = 0;
                }
            } else {
                qualifyingMs = 0;
            }
        }
        return heavy;
    }
};

// Worker only. A latched idle edge alone is stale during a scan or a TX burst.
struct AutoPause {
    using Receipt = opd_awdl_watch::Receipt;
    bool on;
    uint64_t attempts, pauses, resumes;
    StaLoad staLoad;

    void start(Monitor &m, uint64_t nowMs, uint64_t ignoreUpAt = 0) {
        on = true;
        attempts = pauses = resumes = 0;
        staLoad.reset();
        m.quietFrom = nowMs;
        m.latched = false;
        m.probing = false;
        m.probeDataSeen = false;
        m.probeLastData = 0;
        m.probeUpAt = ignoreUpAt;
    }
    void stop(Receipt &r, uint64_t now) {
        if (on) r.resume(now);
        on = false;
        staLoad.reset();
    }
    bool evaluateStaLoad(const Receipt &r, uint64_t nowMs, uint64_t bytes, uint32_t joinGen,
                         bool staUsable, bool bytesValid) {
        if (!on || r.view.state == Receipt::Failed) {
            staLoad.reset();
            return false;
        }
        if (!staUsable) return staLoad.update(nowMs, 0, joinGen, false);
        if (bytesValid) return staLoad.update(nowMs, bytes, joinGen, true);
        return staLoad.heavy;
    }
    bool offer(Monitor &m, Receipt &r, uint64_t now, uint64_t ticket) {
        if (!on || !m.enabled || !m.latched || m.lastMask || !ticket || ticket != m.run ||
            r.live() || r.view.state == Receipt::Failed) return false;
        if (!r.pause(now, ticket, m.sta, m.probing)) return false;
        ++attempts;
        // A rejected STOP must wait for another complete idle window.
        m.quietFrom = now / Receipt::Ms;
        m.latched = false;
        m.probing = false;
        m.probeDataSeen = false;
        m.probeLastData = 0;
        return true;
    }
    bool stepGated(Monitor &m, Receipt &r, uint64_t nowNs, uint64_t nowMs,
                   uint32_t staMHz, uint32_t awdlMHz, uint32_t mask,
                   uint64_t run, uint64_t ticket, bool fromTimeout,
                   uint64_t upAt, bool freshSvc, bool staUsable, bool heavy) {
        if (on && !heavy) mask |= bit(StaLight);
        m.step(nowMs, staMHz, awdlMHz, mask, run, fromTimeout, upAt, freshSvc);
        if (on && staUsable && !heavy && r.live()) {
            r.request(Receipt::StaLight, nowNs);
            return false;
        }
        return offer(m, r, nowNs, ticket);
    }
};

// Drop non-directed multicast/broadcast TX while the AWDL radio is parked so
// background traffic cannot fill the bounded wake queue or burst stale frames.
inline bool awdlShouldDropParkedTx(bool queuedOnly, bool directed) {
    return queuedOnly && !directed;
}

inline uint64_t dataQuietMs(bool probePause) {
    return probePause ? Monitor::ProbeQuietMs : Monitor::ActiveMs;
}

inline bool rxTxBusy(uint64_t lastMs, uint64_t sinceMs, bool probePause) {
    return lastMs && (lastMs > sinceMs || sinceMs - lastMs < dataQuietMs(probePause));
}

// Record a directed service request before its synchronous TX callback.
// Passive presence and unrelated SETs leave idle timing unchanged.
inline bool isResolveSet(int32_t type, const uint8_t *p, size_t n) {
    if (type == SHENG_A80211_AWDL_PEER_SVC_REQ && p && n >= SHENG_AWDL_PEER_SVC_REQ_HDR_BYTES &&
        !p[10] && opd2515_awdl::AwdlTarget::valid(p + 4)) {
        const size_t size = size_t(p[16]) | (size_t(p[17]) << 8);
        return size >= 3 && size <= n - SHENG_AWDL_PEER_SVC_REQ_HDR_BYTES;
    }
    return false;
}

uint32_t session();
uint32_t snapshot();
void record(uint32_t id, Signal kind);
void recordChange(uint32_t id, uint32_t before, uint32_t after);

} // namespace opd_awdl_observe
