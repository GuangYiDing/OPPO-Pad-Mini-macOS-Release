// SPDX-License-Identifier: BSD-2-Clause-Patent
// Inline ANE methods and packet offsets follow sqlsec/Snapdragon-Hackintosh
// eaa3489 X1ECdspService.cpp / x1e_aned.mm on macOS 27.3.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
// See tools/tablet/OPDNativeNPU/LICENSE.sqlsec.
#pragma once
#include "Opd2515AneAbi.h"
#include "Opd2515AneCompiled.h"

namespace opd_ane {
constexpr unsigned Slots = 16;
constexpr unsigned MaxSurfaces = 255;
constexpr unsigned MaxEvents = 64;
constexpr unsigned EventStride = 48;
constexpr uint32_t RequestMs = 15000;
constexpr unsigned NoSlot = Slots;

// The two launch events are a pair. Reserve them only while the exclusive
// provider owns the bridge. Never overwrite an existing positive match or
// an unknown resource. Self-tests and the private XPC profile don't publish.
struct ProviderSignals {
    enum class State : uint8_t { Absent, Off, On, Other };
    static const char *key(unsigned i) { return i ? "aneuserd" : "aned"; }
    State before[2];
    unsigned owned;

    template<class Resources> bool restore(Resources &io) {
        bool ok = true;
        while (owned) {
            unsigned i = --owned;
            if (io.read(i) != State::On) {
                ok = false;
                continue;
            }
            io.write(i, before[i]);
            if (io.read(i) != before[i]) ok = false;
        }
        return ok;
    }

    template<class Resources> bool publish(Resources &io) {
        if (owned) return false;
        for (unsigned i = 0; i < 2; ++i) {
            before[i] = io.read(i);
            if (before[i] != State::Absent && before[i] != State::Off) return false;
        }
        for (unsigned i = 0; i < 2; ++i) {
            if (io.read(i) != before[i]) break;
            io.write(i, State::On);
            if (io.read(i) != State::On) break;
            ++owned;
        }
        // The owner will close on a partial failure so that rollback errors
        // are reported independently from the publication failure.
        return owned == 2;
    }
};

inline uint64_t u64(const uint8_t *p) {
    uint64_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

// The registered FrameDone belongs to one client, but each submission
// keeps its own copy until its wakeup port receives that frame.
struct FrameTarget {
    uint64_t function, context;
    void update(const X1ECdspAneReq &r, int32_t result) {
        if (result) return;
        if (r.selector == 0 && r.structInSz >= 24)
            *this = {u64(r.structIn + 8), u64(r.structIn + 16)};
        else if (r.selector == 0 || r.selector == 1)
            *this = {};
    }
};

// A slot belongs to its submitter from reserve through release. The worker
// receives a copy, never the slot. Only an in-flight ticket can access it.
// Its ID does not alias a new request after a timeout or worker reconnect.
struct Queue {
    enum Stage : uint8_t { Free, Preparing, Ready, Running, Done, Aborted };
    struct Delivery { bool done, ok; };
    struct Item {
        Stage stage;
        uint64_t id;
        FrameTarget target;
        FrameTarget *registration;
        Delivery *delivery;
    } entries[Slots];
    uint64_t sequence;
    uint32_t controllers;

    // Never alias handles from a closed control connection on a later
    // connection, even if both were opened by the very same daemon.
    // A physical close cannot depend on a vacant request slot or on the
    // process sending DeviceClose. Keep a notice until the provider reads it.
    struct Controller { uint32_t token, pid; bool closing; } owners[64];
    uint32_t controller(uint32_t pid) {
        if (controllers == UINT32_MAX) return 0;
        for (auto &owner : owners) {
            if (owner.token) continue;
            owner = {++controllers, pid, false};
            return owner.token;
        }
        return 0;
    }
    void closeController(uint32_t token) {
        for (auto &owner : owners)
            if (owner.token == token) { owner.closing = true; return; }
    }
    bool takeClose(X1ECdspAneReq &r) {
        for (auto &owner : owners) {
            if (!owner.closing) continue;
            // ID zero is reserved for one-way retirement; never a user ticket.
            __builtin_memset(&r, 0, sizeof(r));
            r.pid = owner.pid;
            r.reserved = owner.token;
            r.ucType = NativeControl;
            r.selector = 1;
            owner = {};
            return true;
        }
        return false;
    }

    unsigned reserve(FrameTarget target = {}, FrameTarget *registration = nullptr) {
        for (unsigned i = 0; i < Slots; ++i) {
            if (entries[i].stage == Free) {
                entries[i] = {Preparing, 0, target, registration, nullptr};
                return i;
            }
        }
        return NoSlot;
    }
    uint64_t submit(unsigned i) {
        if (entries[i].stage != Preparing || sequence == UINT64_MAX) return 0;
        entries[i].stage = Ready;
        entries[i].id = ++sequence;
        return sequence;
    }
    unsigned take() {
        unsigned first = NoSlot;
        for (unsigned i = 0; i < Slots; ++i) {
            if (entries[i].stage == Ready && (first == NoSlot || entries[i].id < entries[first].id))
                first = i;
        }
        if (first != NoSlot) entries[first].stage = Running;
        return first;
    }
    unsigned find(uint64_t id) const {
        for (unsigned i = 0; i < Slots; ++i)
            if (entries[i].stage == Running && entries[i].id == id) return i;
        return NoSlot;
    }
    bool live(unsigned i, uint64_t id, uint64_t now, const uint64_t &until) const {
        return i < Slots && entries[i].stage == Running && entries[i].id == id && now < until;
    }
    Delivery *acknowledge(unsigned i, bool ok) {
        auto *ack = entries[i].delivery;
        entries[i].delivery = nullptr;
        if (ack) *ack = {true, ok};
        return ack;
    }
    bool abort(unsigned i) {
        auto &s = entries[i].stage;
        if (s != Preparing && s != Ready && s != Running) return false;
        s = Aborted;
        return true;
    }
    enum EventStep { Poll, Signalled, Expired, Interrupted };
    EventStep eventStep(unsigned i, uint64_t now, uint64_t until, uint64_t completed, uint64_t goal) const {
        if (entries[i].stage != Preparing) return Interrupted;
        if (now >= until) return Expired;
        return completed >= goal ? Signalled : Poll;
    }
    bool active(unsigned i) const {
        return entries[i].stage == Ready || entries[i].stage == Running;
    }
    void finish(unsigned i) { entries[i].stage = Done; }
    void release(unsigned i) { entries[i] = {}; }
};

inline uint32_t u32(const uint8_t *p) {
    uint32_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

// ANEProgramRequestArgs: 255 surface IDs, then 255 symbol indices. The
// first group names inputs, the second outputs. Only outputs may be written.
struct Surfaces {
    uint32_t inputs, count;
    uint32_t ids[MaxSurfaces];

    bool parse(const X1ECdspAneReq &r) {
        inputs = count = 0;
        if (!r.isAsync || r.selector != 2) return true;
        if (r.structInSz < 0x820) return false;
        const uint32_t ni = u32(r.structIn + 0x20), no = u32(r.structIn + 0x81c);
        if (!ni || !no || ni >= MaxSurfaces || no > MaxSurfaces - ni) return false;
        for (uint32_t i = 0; i < ni + no; ++i) {
            ids[i] = u32(r.structIn + 0x24 + 4 * i);
            if (!ids[i]) return false;
        }
        inputs = ni;
        count = ni + no;
        return true;
    }
    unsigned index(uint32_t sid, uint32_t op) const {
        if (op == OpdAneRead || op == OpdAneWrite) {
            for (unsigned i = op == OpdAneWrite ? inputs : 0; i < count; ++i)
                if (ids[i] == sid) return i;
        }
        return MaxSurfaces;
    }
};

inline bool validTransfer(const OpdAneTransferIn &in) {
    return in.reqId && in.surfaceId && in.op <= OpdAneWrite && in.len <= OPD_ANE_MAX_BYTES &&
           (in.len ? in.userVa != 0 && in.userVa <= UINT64_MAX - in.len :
                     in.op == OpdAneRead && !in.userVa);
}

inline uint64_t capacity(uint64_t offset, uint64_t size, uint64_t storage) {
    // A view can start partway into a page-rounded allocation. Never
    // expose more than the surface or the remaining descriptor span.
    if (offset >= storage || size > OPD_ANE_MAX_BYTES) return 0;
    return size < storage - offset ? size : storage - offset;
}

// Metadata copyout and async notification happen on the submitting task.
// Do not count either as delivered until that task reports success.
inline bool needsDelivery(const X1ECdspAneResp &r, bool metadata) {
    return !r.kr && (metadata || r.sendAsync);
}

inline bool validResponse(const X1ECdspAneResp &r, const X1ECdspAneReq &req, uint32_t scalars) {
    return r.structOutSz <= req.structOutCap && r.structOutSz <= X1E_ANE_MAX_STRUCT &&
           r.scalarOutCnt <= scalars && r.scalarOutCnt <= 16 &&
           r.sendAsync <= req.isAsync && r.asyncRefCnt <= 16 && (r.sendAsync || !r.asyncRefCnt);
}

inline bool eventsFit(uint64_t address, uint32_t waits, uint32_t signals) {
    return address <= UINT64_MAX - 8 - 2 * MaxEvents * EventStride &&
           waits <= MaxEvents && signals <= MaxEvents;
}
} // namespace opd_ane
