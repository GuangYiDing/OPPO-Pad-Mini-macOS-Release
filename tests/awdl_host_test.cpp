// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host C++ unit test suite for OPD2515 AWDL L2 protocol engine.
// Compiles directly against board/opd2515/package/Opd2515AwdlProto.h under ASan+UBSan.
#include "Opd2515AwdlProto.h"
#include "Opd2515WifiAwdlCore.h"
#include "Opd2515WifiAwdlObserve.h"

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

using namespace opd2515_awdl;

namespace {

static void testAwdlBusyPeer() {
    // A new sync broadcast must not displace the phone that just used the link.
    AwdlHwPeer p[8] = {};
    uint8_t ninth[6] = {2,0,0,0,0,9};
    for (unsigned i = 0; i < 8; ++i) {
        p[i].held = p[i].inUse = true;
        p[i].mac[0] = 2;
        p[i].mac[5] = uint8_t(i + 1);
        p[i].lastUsedMs = i + 1;
    }
    assert(claimAwdlHwPeerSlot(p, ninth) == 0);
    assert(!p[0].inUse && p[0].held); // no new TX can use the victim during drain
    assert(p[0].resetCurrent(p[0].mac, 7, 7));
    assert(!p[0].resetCurrent(p[0].mac, 7, 0)); // OFF while draining
    assert(!p[0].resetCurrent(p[0].mac, 7, 8)); // OFF + ON
    assert(!p[0].resetCurrent(ninth, 7, 7)); // changed slot
    p[0].posted(p[0].mac, 15, 0, 7, 7);
    assert(p[0].lastUsedMs == 1);
    p[0].inUse = true;
    uint8_t eth[14] = {};
    memcpy(eth, ninth, 6);
    memcpy(eth + 6, p[0].mac, 6);
    assert(awdlUnicastToSelf(eth, 14, ninth));
    assert(!awdlUnicastToSelf(eth, 13, ninth));
    assert(!awdlUnicastToSelf(eth, 14, p[2].mac));
    eth[6] |= 1;
    assert(!awdlUnicastToSelf(eth, 14, ninth));
    p[0].posted(p[0].mac, 20, -ENOBUFS, 7, 7);
    p[0].posted(p[0].mac, 20, 0, 7, 8); // restart
    p[0].posted(ninth, 20, 0, 7, 7);    // slot reused
    assert(p[0].lastUsedMs == 1);
    p[0].posted(p[0].mac, 20, 0, 7, 7);
    p[0].used(1); // delayed completion
    assert(claimAwdlHwPeerSlot(p, ninth) == 1);
    assert(claimAwdlHwPeerSlot(p, p[0].mac) == 0);
    assert(p[0].inUse && !p[1].inUse && p[1].held);
    p[1].used(21);
    assert(p[1].lastUsedMs == 2 && claimAwdlHwPeerSlot(p, p[1].mac) == 1);
    p[7].held = p[7].inUse = false;
    assert(claimAwdlHwPeerSlot(p, ninth) == 7);
}

static void testAwdlAddressAndPublication() {
    const uint8_t a[6] = {2,1,2,3,4,5}, b[6] = {6,1,2,3,4,5};
    const uint8_t zero[6] = {}, group[6] = {1};
    // A queued SET 117 must use the address that XNU accepted most recently,
    // even when the rotation happened before the worker's first CREATE.
    // Preserve the all-zero reset at the setter, using the board address
    // as the actual proposal. A zero MAC must never reach a VDEV CREATE.
    assert(opd_awdl_resolve_mac(zero, a) == a);
    assert(opd_awdl_resolve_mac(b, a) == b);
    assert(opd_awdl_resolve_mac(group, a) == group);
    AwdlTarget early{};
    early.seed(a);
    early.request(true);
    // IEEE 802 individual address for a remote peer, even before START.
    const uint8_t global[6] = {0,1,2,3,4,5}, all[6] = {255,255,255,255,255,255};
    assert(early.nodeSession(b) && early.nodeSession(global));
    assert(!early.nodeSession(group) && !early.nodeSession(all) && !early.nodeSession(zero));
    assert(!early.nodeSession(a) && early.nodeSession(nullptr) == early.peerSession);
    const auto oldRequest = early.generation;
    assert(early.beginMac(b) == MacChange::Apply);
    assert(!early.nodeSession(a) && early.nodeSession(b));
    early.endMac(b);
    assert(early.nodeSession(a) && !early.nodeSession(b));
    early.request(true);
    assert(early.pending && early.want && !memcmp(early.mac, b, 6));
    early.complete(oldRequest, true);
    assert(!early.ticket());
    early.complete(early.generation, true);
    assert(early.ticket() && !early.accepts(oldRequest));

    AwdlTarget t{};
    t.seed(a);
    t.seed(b);
    assert(!memcmp(t.mac, a, 6) && !t.ticket());
    assert(t.beginMac(nullptr) == MacChange::Invalid);
    assert(t.beginMac(zero) == MacChange::Invalid);
    assert(t.beginMac(group) == MacChange::Invalid);
    assert(t.beginMac(a) == MacChange::Same && !t.pending);
    t.request(true);
    const uint64_t first = t.generation;
    assert(first && !t.ticket() && t.pending);
    t.pending = false;
    t.complete(first, false);
    assert(!t.ticket());
    t.complete(first, true);
    assert(t.ticket() == first);
    assert(t.beginMac(b) == MacChange::Apply && !t.ticket());
    assert(t.beginMac(a) == MacChange::Busy);
    bool blocked = false;
    assert(!t.canPost(first, &blocked) && blocked);
    blocked = false;
    assert(!t.canPost(first + 1, &blocked) && !blocked);
    // ifnet_set_lladdr rejection reopens the previously accepted request.
    t.endMac(nullptr);
    assert(t.ticket() == first && !memcmp(t.mac, a, 6) && !t.pending);
    assert(t.canPost(first, &blocked) && !blocked);

    AwdlPublished p{};
    int up = 0, down = 0, events = 0;
    auto current = [&] { return t; };
    auto sync = [&](uint8_t role, bool postKev = true) {
        assert(postKev);
        if (role) assert(role == 2 && current().ticket() == p.up);
        else assert(!p.up);
        ++events;
        return true;
    };
    // Link callbacks run unlocked. OFF/ON inside UP must skip that UP's role,
    // retain a DOWN, and not let even an identical address rescue an old frame.
    auto link = [&](uint64_t id) {
        if (id) {
            assert(id == t.ticket());
            if (++up == 1) { t.request(false); t.request(true); }
        } else if (++down == 1) return false;
        return true;
    };
    p.publish(current, link, sync, 2);
    assert(p.up == first && up == 1 && !events && !t.ticket());
    t.complete(first, true);
    assert(!t.ticket());
    t.complete(t.generation, true);
    assert(t.ticket() && !t.accepts(first));
    p.publish(current, link, sync, 2);
    assert(p.up == first && down == 1 && up == 1 && !events);
    p.publish(current, link, sync, 2);
    assert(!p.up && down == 2 && up == 1 && events == 1);
    p.publish(current, link, sync, 2);
    p.publish(current, link, sync, 2); // unchanged peer notification
    assert(p.up == t.ticket() && up == 2 && down == 2 && events == 2);

    assert(t.beginMac(b) == MacChange::Apply);
    p.publish(current, link, sync, 1); // freeze suppresses all positive notifications
    assert(up == 2 && down == 2 && events == 2);
    t.endMac(nullptr);
    p.publish(current, link, sync, 2);
    assert(up == 2 && down == 2 && events == 2);
    // Disabling the interface during a failed address change lost the real
    // link, even though the same generation and role are still desired.
    p.publish(current, link, sync, 2, false);
    assert(up == 3 && down == 2 && events == 2 && p.up == t.ticket());
    const uint64_t queued = t.ticket();
    assert(t.beginMac(b) == MacChange::Apply);
    t.endMac(b);
    assert(t.beginMac(a) == MacChange::Apply);
    t.endMac(a);
    t.complete(queued, true);
    assert(t.pending && !t.ticket() && !memcmp(t.mac, a, 6));
    assert(!t.canPost(queued, &blocked) && !blocked);
    t.complete(t.generation, true);
    assert(!t.accepts(queued) && !t.accepts(0));
    assert(t.beginMac(b) == MacChange::Apply);
    t.request(false);
    t.endMac(nullptr);
    assert(!t.want && !t.ticket() && !memcmp(t.mac, a, 6));

    // Zero is DOWN. UINT64_MAX is reserved for in-progress IOKit updates.
    t.generation = UINT64_MAX - 1;
    t.request(true);
    t.complete(t.generation, true);
    assert(t.ticket() && t.ticket() != UINT64_MAX);
}

static void testAwdlInterruptedSync() {
    const uint8_t a[6] = {2,1}, b[6] = {6,2};
    AwdlTarget t{};
    t.seed(a);
    t.request(true);
    t.complete(t.generation, true);
    AwdlPublished p{};
    std::string kev, iouc;
    bool blocked = true;
    auto sync = [&](uint8_t role, bool postKev = true) {
        if (postKev) kev += char('0' + role);
        if (role && blocked) return false; // lost the ticket after KEV
        iouc += char('0' + role);
        return true;
    };
    auto publish = [&](uint8_t role, bool attached = true) {
        p.publish([&] { return t; }, [](uint64_t) { return true; }, sync, role, attached);
    };
    publish(2);
    assert(!p.role && kev == "2" && iouc.empty());
    assert(t.beginMac(b) == MacChange::Apply);
    publish(2);
    t.endMac(nullptr);
    for (unsigned i = 0; i < 3; ++i) publish(2, false);
    assert(!p.role && kev == "2" && iouc.empty());
    blocked = false;
    publish(2, false);
    publish(2);
    assert(p.role == 2 && kev == "2" && iouc == "2");

    // The old role returns after KEV saw a new one but before IOUC did.
    blocked = true;
    publish(1);
    blocked = false;
    publish(2);
    assert(p.role == 2 && kev == "212" && iouc == "22");

    blocked = true;
    publish(1);
    t.request(false);
    publish(1);
    t.request(true);
    t.complete(t.generation, true);
    blocked = false;
    publish(1);
    assert(p.role == 1 && kev == "212101" && iouc == "2201");
}

static void postAwdlNode(sheng_awdl_nodes &n, const uint8_t mac[6], bool admitted) {
    sheng_awdl_nodes_ppp_done(&n, mac);
    if (admitted) assert(sheng_awdl_nodes_finish_hw(&n, mac, OPD_AWDL_PEER_QUEUED));
}

static void testAwdlPeerAdmission() {
    const uint8_t mac[6] = {2,1};
    sheng_awdl_nodes n{};
    sheng_awdl_nodes_down(&n, 1);
    opd_awdl_status s{};
    s.enabled = 1;
    s.peer_count = 1;
    memcpy(s.peers[0].mac, mac, 6);
    sheng_awdl_node_event e{};
    auto take = [&] {
        sheng_awdl_nodes_update(&n, &s);
        assert(sheng_awdl_nodes_take_events(&n, &e, 1) == 1 && !n.event_count);
    };
    postAwdlNode(n, mac, false);
    take();
    assert(e.needs_hw && !sheng_awdl_nodes_claim(&n, mac)); // queue full
    sheng_awdl_nodes_finish_batch(&n);
    take();
    assert(e.needs_hw && sheng_awdl_nodes_finish_hw(&n, mac, OPD_AWDL_PEER_QUEUED));
    assert(sheng_awdl_nodes_claim(&n, mac));
    sheng_awdl_nodes_finish_batch(&n);

    postAwdlNode(n, mac, false); // repeated 415 during a freeze
    take();
    assert(e.needs_hw && sheng_awdl_nodes_finish_hw(&n, mac, OPD_AWDL_PEER_QUEUED));
    assert(!sheng_awdl_nodes_claim(&n, mac)); // already announced
    sheng_awdl_nodes_finish_batch(&n);
    postAwdlNode(n, mac, false);
    s.peer_count = 0;
    take();
    assert(e.kind == SHENG_AWDL_NODE_ABSENT && !n.node[0].deferred);
    sheng_awdl_nodes_finish_batch(&n);

    for (bool queued : {false, true}) {
        postAwdlNode(n, mac, queued);
        take();
        assert(sheng_awdl_nodes_finish_hw(&n, mac, OPD_AWDL_PEER_CANCELLED)); // cancelled before claim
        assert(!sheng_awdl_nodes_finish_hw(&n, mac, OPD_AWDL_PEER_QUEUED) && !sheng_awdl_nodes_claim(&n, mac));
        sheng_awdl_nodes_finish_batch(&n);
    }

    // A new 415 may arrive after expiry but before the next snapshot.
    postAwdlNode(n, mac, true);
    take();
    assert(sheng_awdl_nodes_claim(&n, mac));
    sheng_awdl_nodes_finish_batch(&n);
    assert(sheng_awdl_nodes_finish_hw(&n, mac, OPD_AWDL_PEER_EXPIRED));
    postAwdlNode(n, mac, false);
    sheng_awdl_nodes_update(&n, &s);
    assert(n.event_count == 2 && n.events[0].kind == SHENG_AWDL_NODE_ABSENT);
    assert(n.events[1].kind == SHENG_AWDL_NODE_PRESENT && n.events[1].needs_hw);
}

static void testAwdlPeerRestart() {
    const uint8_t x[6] = {2,1}, y[6] = {6,2}, a[6] = {10,3}, b[6] = {14,4};
    AwdlTarget t{};
    t.seed(a);
    t.request(true);
    t.complete(t.generation, true);
    sheng_awdl_nodes n{};
    sheng_awdl_nodes_down(&n, t.peerSession);
    sheng_awdl_node_event e[4] = {};
    auto take = [&] {
        const auto count = sheng_awdl_nodes_take_events(&n, e, 4);
        for (uint32_t i = 0; i < count; ++i) {
            if (e[i].needs_hw) assert(sheng_awdl_nodes_finish_hw(&n, e[i].mac, OPD_AWDL_PEER_QUEUED));
            if (e[i].kind == SHENG_AWDL_NODE_PRESENT) assert(sheng_awdl_nodes_claim(&n, e[i].mac));
        }
        if (count) sheng_awdl_nodes_finish_batch(&n);
        return count;
    };
    opd_awdl_status status{};
    status.enabled = 1;
    status.peer_count = 1;
    memcpy(status.peers[0].mac, x, 6);
    postAwdlNode(n, x, true);
    sheng_awdl_nodes_update(&n, &status);
    assert(take() == 1 && e[0].kind == SHENG_AWDL_NODE_PRESENT);
    const auto old = t.ticket();
    t.invalidate(true); // in-place bandwidth recovery, same peers
    assert(!t.ticket() && t.peerSession == old);
    sheng_awdl_nodes_down(&n, t.peerSession);
    assert(take() == 1 && e[0].kind == SHENG_AWDL_NODE_ABSENT);
    postAwdlNode(n, y, false); // 415 before link publication
    sheng_awdl_nodes_down(&n, t.peerSession);
    assert(take() == 0);
    t.complete(t.generation, true);
    assert(t.ticket() != old);
    sheng_awdl_nodes_update(&n, &status);
    assert(take() == 2 && e[0].kind == SHENG_AWDL_NODE_PRESENT && e[1].kind == SHENG_AWDL_NODE_PRESENT);
    assert(!memcmp(e[0].mac, x, 6) && !memcmp(e[1].mac, y, 6));
    assert(!e[0].needs_hw && e[1].needs_hw);
    sheng_awdl_nodes_update(&n, &status);
    assert(!take());
    status.peer_count = 0;
    sheng_awdl_nodes_update(&n, &status);
    assert(take() == 1 && e[0].kind == SHENG_AWDL_NODE_ABSENT && !memcmp(e[0].mac, x, 6));
    // A new 415 can precede the next received frame after expiry.
    postAwdlNode(n, x, true);
    postAwdlNode(n, x, true);
    sheng_awdl_nodes_update(&n, &status);
    assert(take() == 1 && e[0].kind == SHENG_AWDL_NODE_PRESENT && !memcmp(e[0].mac, x, 6));
    sheng_awdl_nodes_update(&n, &status);
    assert(!take());
    status.peer_count = 1;
    sheng_awdl_nodes_update(&n, &status);
    assert(!take());
    status.peer_count = 0;
    sheng_awdl_nodes_update(&n, &status);
    assert(take() == 1 && e[0].kind == SHENG_AWDL_NODE_ABSENT && !memcmp(e[0].mac, x, 6));
    // STOP removed the HW request for each unlisted 415. Restore both the
    // announced peer and one awaiting handoff, but leave expired x absent.
    const uint8_t z[6] = {18,5};
    postAwdlNode(n, z, true);
    t.invalidate(true);
    sheng_awdl_nodes_down(&n, t.peerSession);
    assert(take() == 1 && e[0].kind == SHENG_AWDL_NODE_ABSENT && !memcmp(e[0].mac, y, 6));
    t.complete(t.generation, true);
    sheng_awdl_nodes_update(&n, &status);
    assert(take() == 2 && e[0].kind == SHENG_AWDL_NODE_PRESENT && e[1].kind == SHENG_AWDL_NODE_PRESENT);
    assert(!memcmp(e[0].mac, y, 6) && !memcmp(e[1].mac, z, 6) && e[0].needs_hw && e[1].needs_hw);
    sheng_awdl_nodes_update(&n, &status);
    assert(!take());

    // OFF/ON coalesced before a worker tick still starts an empty session.
    t.request(false);
    t.request(true);
    sheng_awdl_nodes_down(&n, t.peerSession);
    assert(take() == 2 && e[0].kind == SHENG_AWDL_NODE_ABSENT && e[1].kind == SHENG_AWDL_NODE_ABSENT);
    assert(!memcmp(e[0].mac, y, 6) && !memcmp(e[1].mac, z, 6));
    status.peer_count = 1;
    sheng_awdl_nodes_update(&n, &status);
    assert(!take());
    postAwdlNode(n, x, false);
    assert(t.beginMac(b) == MacChange::Apply);
    t.endMac(b);
    sheng_awdl_nodes_down(&n, t.peerSession);
    sheng_awdl_nodes_update(&n, &status);
    assert(!take());
    postAwdlNode(n, y, false);
    sheng_awdl_nodes_clear(&n); // sleep
    sheng_awdl_nodes_update(&n, &status);
    assert(!n.session && !take());
}

static void testAwdlNodeHandoff() {
    sheng_awdl_nodes n{};
    sheng_awdl_node_event events[32]{};
    opd_awdl_status status{};
    status.enabled = 1;
    auto take = [&] {
        sheng_awdl_nodes_update(&n, &status);
        const auto count = sheng_awdl_nodes_take_events(&n, events, 32);
        if (count) sheng_awdl_nodes_finish_batch(&n);
        return count;
    };
    uint8_t peer[6] = {2,1};
    for (int active = 0; active <= 1; ++active) {
        sheng_awdl_nodes_down(&n, 1);
        postAwdlNode(n, peer, active);
        assert(take() == 1 && events[0].kind == SHENG_AWDL_NODE_PRESENT);
        // A freeze after extraction must leave the same candidate available.
        assert(take() == 1 && events[0].kind == SHENG_AWDL_NODE_PRESENT);
        assert(events[0].needs_hw == !active && !memcmp(events[0].mac, peer, 6));
        sheng_awdl_nodes_clear(&n);
        assert(!take());
    }

    // Before the first worker pass the first nine registrations were replaced.
    // The stack must learn the surviving 16, without withdrawals for unseen peers.
    sheng_awdl_nodes_down(&n, 2);
    for (uint8_t i = 1; i <= 25; ++i) {
        peer[5] = i;
        postAwdlNode(n, peer, true);
    }
    assert(take() == 16 && !n.event_drops);
    uint32_t mask = 0;
    for (unsigned i = 0; i < 16; ++i) {
        const auto &e = events[i];
        assert(e.kind == SHENG_AWDL_NODE_PRESENT && !e.needs_hw);
        assert(e.mac[5] >= 10 && e.mac[5] <= 25);
        mask |= 1u << (e.mac[5] - 10);
    }
    assert(mask == 0xffffu);
    for (unsigned i = 0; i < 16; ++i) assert(sheng_awdl_nodes_claim(&n, events[i].mac));
    assert(!take());

    // Even a complete turnover fits 16 withdrawals plus 16 new candidates.
    for (uint8_t i = 26; i <= 64; ++i) {
        peer[5] = i;
        postAwdlNode(n, peer, true);
    }
    assert(take() == 32 && !n.event_drops);
    for (unsigned i = 0; i < 16; ++i) {
        assert(events[i].kind == SHENG_AWDL_NODE_ABSENT && events[i].mac[5] == 10 + i);
        assert(events[i + 16].kind == SHENG_AWDL_NODE_PRESENT);
    }
    // A concurrent SET can replace an already extracted candidate.
    peer[5] = 65;
    postAwdlNode(n, peer, true);
    peer[5] = 49;
    assert(!sheng_awdl_nodes_claim(&n, peer));
}

static void testAwdlPresenceUnreachable() {
    // XNU nd6_alt_node_present returns EHOSTUNREACH if the scoped route is
    // missing. A 415 may arrive before the first listing or while listed.
    const uint8_t mac[6] = {2,1};
    for (unsigned listed = 0; listed <= 1; ++listed) {
        sheng_awdl_nodes n{};
        sheng_awdl_node_event event{};
        opd_awdl_status status{};
        status.enabled = 1;
        status.peer_count = listed;
        memcpy(status.peers[0].mac, mac, 6);
        sheng_awdl_nodes_down(&n, 1);
        postAwdlNode(n, mac, true);
        auto claim = [&] {
            sheng_awdl_nodes_update(&n, &status);
            assert(sheng_awdl_nodes_take_events(&n, &event, 1) == 1);
            assert(event.kind == SHENG_AWDL_NODE_PRESENT && !event.needs_hw);
            assert(sheng_awdl_nodes_claim(&n, mac));
        };
        claim();
        sheng_awdl_nodes_unreachable(&n, 1, mac);
        sheng_awdl_nodes_finish_batch(&n);
        assert(!sheng_awdl_nodes_take_events(&n, &event, 1)); // no immediate retry
        assert(!n.node[0].announced && n.node[0].seen == listed);
        assert(n.node[0].deferred == (listed ? 0 : SHENG_AWDL_NODE_PENDING));
        if (listed) {
            // The peer can disappear after take but before the unlocked handoff.
            sheng_awdl_nodes_update(&n, &status);
            assert(sheng_awdl_nodes_take_events(&n, &event, 1) == 1);
            status.peer_count = 0;
            sheng_awdl_nodes_update(&n, &status);
            assert(!sheng_awdl_nodes_claim(&n, event.mac));
            sheng_awdl_nodes_finish_batch(&n);
            assert(!n.event_count && !n.node[0].announced);
            status.peer_count = 1;
        }
        claim(); // next natural snapshot, without a new 415

        // A 415 during an address freeze still needs its hardware request.
        postAwdlNode(n, mac, false);
        sheng_awdl_nodes_unreachable(&n, 1, mac);
        sheng_awdl_nodes_finish_batch(&n);
        sheng_awdl_nodes_update(&n, &status);
        assert(sheng_awdl_nodes_take_events(&n, &event, 1) == 1 && event.needs_hw);
        assert(sheng_awdl_nodes_finish_hw(&n, mac, OPD_AWDL_PEER_QUEUED));
        assert(sheng_awdl_nodes_claim(&n, mac));
        sheng_awdl_nodes_finish_batch(&n);
        sheng_awdl_nodes_update(&n, &status);
        assert(!n.event_count && !n.event_drops); // success stays published
    }
}

static void testAwdlNodeNotificationOrder() {
    uint8_t mac[6] = {2,1};
    sheng_awdl_nodes n{};
    opd_awdl_status status{};
    status.enabled = 1;
    sheng_awdl_nodes_down(&n, 1);
    postAwdlNode(n, mac, true);
    sheng_awdl_nodes_update(&n, &status);
    sheng_awdl_node_event batch[32]{}, other[32]{};
    assert(sheng_awdl_nodes_take_events(&n, batch, 32) == 1);
    assert(batch[0].kind == SHENG_AWDL_NODE_PRESENT && sheng_awdl_nodes_claim(&n, mac));

    // Power-off or sleep after claim, before the unlocked presence callback.
    // The competing drain cannot deliver absence first, even on reentry.
    sheng_awdl_nodes_clear(&n);
    assert(!sheng_awdl_nodes_take_events(&n, other, 32));

    // A new session reuses the MAC. Refreshing its candidate must preserve
    // the previous withdrawal. Take just that withdrawal and pause in it.
    sheng_awdl_nodes_down(&n, 2);
    postAwdlNode(n, mac, true);
    sheng_awdl_nodes_unreachable(&n, 1, mac); // failed callback from the old session
    sheng_awdl_nodes_update(&n, &status);
    sheng_awdl_nodes_update(&n, &status);
    sheng_awdl_nodes_finish_batch(&n);
    assert(sheng_awdl_nodes_take_events(&n, batch, 1) == 1);
    assert(batch[0].kind == SHENG_AWDL_NODE_ABSENT && !memcmp(batch[0].mac, mac, 6));
    assert(n.event_count == 1 && n.events[0].kind == SHENG_AWDL_NODE_PRESENT);

    // Repeated status updates must leave one candidate per peer, ready now.
    for (uint8_t i = 0; i < 16; ++i) {
        mac[5] = i;
        postAwdlNode(n, mac, true);
    }
    for (int i = 0; i < 3; ++i) {
        sheng_awdl_nodes_update(&n, &status);
        assert(!sheng_awdl_nodes_take_events(&n, other, 32));
    }
    sheng_awdl_nodes_finish_batch(&n);
    assert(sheng_awdl_nodes_take_events(&n, batch, 32) == 16 && !n.event_drops);
    // Another worker update races the consumer before the first claim.
    sheng_awdl_nodes_update(&n, &status);
    for (unsigned i = 0; i < 16; ++i) {
        assert(batch[i].kind == SHENG_AWDL_NODE_PRESENT && batch[i].mac[5] == i);
        assert(sheng_awdl_nodes_claim(&n, batch[i].mac));
    }

    // Evict peer 0 and re-register it (evicting peer 1). A stale queued
    // presence for 0 must not claim the new registration ahead of its absence.
    mac[5] = 16;
    postAwdlNode(n, mac, true);
    mac[5] = 0;
    postAwdlNode(n, mac, true);
    assert(!sheng_awdl_nodes_claim(&n, mac)); // the previous withdrawal is still queued
    sheng_awdl_nodes_unreachable(&n, 2, mac); // old claim, same MAC registered again
    sheng_awdl_nodes_finish_batch(&n);
    assert(sheng_awdl_nodes_take_events(&n, batch, 32) == 2);
    assert(batch[0].kind == SHENG_AWDL_NODE_ABSENT && batch[0].mac[5] == 0);
    assert(batch[1].kind == SHENG_AWDL_NODE_ABSENT && batch[1].mac[5] == 1);
    sheng_awdl_nodes_finish_batch(&n);
    sheng_awdl_nodes_update(&n, &status);
    assert(sheng_awdl_nodes_take_events(&n, batch, 32) == 2);
    assert(batch[1].kind == SHENG_AWDL_NODE_PRESENT && !memcmp(batch[1].mac, mac, 6));
    assert(sheng_awdl_nodes_claim(&n, mac));
    sheng_awdl_nodes_finish_batch(&n);
    assert(!sheng_awdl_nodes_take_events(&n, batch, 32));
}

static void testAwdlReturningNode() {
    // The 16 registrations outlive the radio's peer list. When only phone 1
    // is back, phone 17 can reuse the oldest withdrawn registration (2).
    enum State { StillHere, Posted, Queued, Relisted, HandingOff, Returning };
    for (bool expired : {false, true}) {
        for (auto state : {StillHere, Posted, Queued, Relisted, HandingOff, Returning}) {
            sheng_awdl_nodes n{};
            sheng_awdl_nodes_down(&n, 1);
            opd_awdl_status s{};
            s.enabled = 1;
            s.peer_count = SHENG_AWDL_MAX_NODES;
            for (unsigned i = 0; i < s.peer_count; ++i) {
                s.peers[i].mac[0] = 2;
                s.peers[i].mac[5] = uint8_t(i + 1);
                postAwdlNode(n, s.peers[i].mac, true);
            }
            sheng_awdl_node_event batch[SHENG_AWDL_MAX_NODE_EVENTS]{};
            auto take = [&] { return sheng_awdl_nodes_take_events(&n, batch, SHENG_AWDL_MAX_NODE_EVENTS); };
            sheng_awdl_nodes_update(&n, &s);
            assert(take() == s.peer_count);
            for (unsigned i = 0; i < s.peer_count; ++i) assert(sheng_awdl_nodes_claim(&n, batch[i].mac));
            sheng_awdl_nodes_finish_batch(&n);

            auto *phone = s.peers[0].mac;
            s.peer_count = state == StillHere ? 1 : 0;
            if (expired) {
                for (unsigned i = s.peer_count; i < SHENG_AWDL_MAX_NODES; ++i)
                    assert(sheng_awdl_nodes_finish_hw(&n, s.peers[i].mac, OPD_AWDL_PEER_EXPIRED));
            } else {
                sheng_awdl_nodes_update(&n, &s);
            }
            assert(take() == SHENG_AWDL_MAX_NODES - s.peer_count);
            sheng_awdl_nodes_finish_batch(&n);
            if (state == Returning) {
                // Action received, before the worker publishes its snapshot.
                sheng_awdl_nodes_listed(&n, phone, nullptr);
                assert(!n.node[0].announced && !n.node[0].deferred && !n.event_count);
            } else if (state == Posted || state == Queued) {
                postAwdlNode(n, phone, state == Queued);
            } else if (state == Relisted || state == HandingOff) {
                s.peer_count = 1;
                sheng_awdl_nodes_update(&n, &s);
                assert(take() == 1 && !memcmp(batch[0].mac, phone, 6));
                if (state == Relisted) assert(sheng_awdl_nodes_claim(&n, phone));
            }
            const uint8_t next[6] = {2,0,0,0,0,17};
            postAwdlNode(n, next, true);
            assert(!n.event_count && !n.event_drops);
            assert(!memcmp(n.node[0].mac, phone, 6) && !memcmp(n.node[1].mac, next, 6));
            if (state == Returning) {
                assert(!n.node[0].announced && !n.node[0].deferred);
                s.peer_count = 1;
                sheng_awdl_nodes_update(&n, &s);
                assert(take() == 2);
                assert(sheng_awdl_nodes_claim(&n, phone));
                sheng_awdl_nodes_finish_batch(&n);
            }
            if (state == HandingOff) assert(sheng_awdl_nodes_claim(&n, phone));
            if (state == Relisted || state == HandingOff) sheng_awdl_nodes_finish_batch(&n);
            if (state == Posted) assert(sheng_awdl_nodes_finish_hw(&n, phone, OPD_AWDL_PEER_QUEUED));
            if (state == Queued || state == Posted) assert(sheng_awdl_nodes_claim(&n, phone));
            assert(sheng_awdl_nodes_claim(&n, next));
            assert(n.node[0].announced && n.node[1].announced);
        }
    }
}

static void testAwdlRotationFrequency() {
    const uint8_t a[6] = {2,1}, b[6] = {6,2}, c[6] = {10,3};
    for (int path = 0; path < 4; ++path) {
        AwdlTarget t{};
        t.seed(a);
        t.request(true);
        t.complete(t.generation, true);
        assert(t.beginMac(b) == MacChange::Apply);
        t.endMac(b);
        if (path == 3) t.requestedFreq = 2437;
        const auto interrupted = t.generation;
        assert(t.startFrequency(5220) == (path == 3 ? 2437u : 5220u));
        assert(t.beginMac(c) == MacChange::Apply);
        t.endMac(c); // completed while STOP waited, so changing is false
        if (path == 1) t.requestedFreq = 5180;
        if (path == 2) { t.request(false); t.request(true); }
        t.complete(interrupted, false);
        const uint32_t expected[] = {5220, 5180, 0, 2437};
        assert(t.startFrequency(0) == expected[path]);
        t.complete(t.generation, true);
        assert(!t.requestedFreq);
        t.request(false);
        t.request(true);
        assert(t.beginMac(a) == MacChange::Apply);
        t.endMac(a);
        assert(!t.startFrequency(5220)); // previous session can still be up before STOP
    }
}

static void testAwdlRecoveryFrequency() {
    const uint8_t a[6] = {2,1}, b[6] = {6,2}, c[6] = {10,3};
    auto recovering = [&] {
        AwdlTarget t{};
        t.seed(a);
        t.request(true);
        t.pending = false;
        t.complete(t.generation, true);
        t.invalidate(true); // worker retains the 5220 MHz radio and peers
        t.pending = false;
        assert(!t.ticket() && !t.requestedFreq);
        return t;
    };
    {
        auto t = recovering();
        const auto repair = t.generation;
        t.defer(repair);
        assert(t.pending && t.startFrequency(5180) == 5180);
        t.request(false);
        t.pending = false;
        t.defer(repair); // stale completion cannot requeue an old repair
        assert(!t.pending && !t.want);
        t.defer(t.generation);
        assert(t.pending && !t.want && !t.ticket());
    }
    // The OS may still be applying the new link address when START
    // backs out. Rollback must resume the old request without a new ON.
    for (int accepted = 0; accepted < 2; ++accepted) {
        auto t = recovering();
        const auto id = t.generation;
        assert(t.beginMac(b) == MacChange::Apply);
        t.defer(id); // START stopped at an address check.
        t.complete(id, false);
        assert(t.pending && t.rotating && !t.ticket());
        t.endMac(accepted ? b : nullptr);
        assert(t.pending && t.startFrequency(5180) == 5180);
        assert(!memcmp(t.mac, accepted ? b : a, 6));
        assert((id != t.generation) == accepted);
    }
    // STOP may wait for a reply after the address check aborted START.
    // A rollback during that wait must not turn the interruption into a failure.
    {
        auto t = recovering();
        const auto id = t.generation;
        assert(t.beginMac(b) == MacChange::Apply);
        t.defer(id);
        t.endMac(nullptr);
        t.complete(id, false);
        assert(t.pending && t.wantsStart() && !t.ticket() && t.startFrequency(5220) == 5220);
        t.pending = false;
        t.complete(id, true);
        assert(t.accepts(id) && !memcmp(t.mac, a, 6));
    }
    // A firmware rejection needs a new ON even if the address is changing.
    {
        auto t = recovering();
        assert(t.beginMac(b) == MacChange::Apply);
        t.complete(t.generation, false);
        t.endMac(nullptr);
        assert(!t.pending && t.failed && !t.wantsStart() && !t.ticket());
    }
    for (int success = 0; success < 2; ++success) {
        auto t = recovering();
        const auto restart = t.generation;
        assert(t.beginMac(b) == MacChange::Apply);
        t.endMac(b); // address changed before the recovery completed
        const auto firstRotation = t.generation;
        t.complete(restart, success);
        assert(!t.ticket() && t.pending && t.startFrequency(5220) == 5220);
        assert(t.beginMac(c) == MacChange::Apply);
        t.endMac(c);
        t.complete(firstRotation, true);
        assert(!t.ticket() && t.startFrequency(5745) == 5220);
        t.request(false);
        t.request(true);
        t.complete(restart, true);
        assert(!t.ticket() && !t.startFrequency(5220));
    }
    // SET 117 may be repeated while working, after failure or after success.
    // Only a new external ON following a completed failure can retry.
    {
        auto t = recovering();
        const auto id = t.generation;
        t.request(true);
        assert(t.generation == id && !t.pending); // still in progress
        t.complete(id, false);
        assert(!t.pending && t.want && !t.ticket()); // no automatic loop
        t.defer(id); // A late success requires cleanup only, never another START.
        assert(t.pending && t.failed && !t.wantsStart());
        t.request(true);
        assert(t.pending && t.generation != id && !t.ticket());
        const auto next = t.generation;
        t.request(true);
        assert(t.pending && t.generation == next);
        t.complete(id, true);
        assert(!t.ticket() && !t.startFrequency(5220));
        t.pending = false;
        t.complete(next, true);
        t.request(true);
        assert(!t.pending && t.ticket() == next);
        t.request(false);
        t.complete(next, false);
        assert(!t.want && !t.ticket());
    }
    {
        auto t = recovering();
        t.invalidate(); // a fresh debug start before a completion
        assert(!t.startFrequency(5220));
    }
    auto t = recovering();
    t.complete(t.generation, true); // no rotation: the restart consumed its hint
    assert(t.ticket() && !t.startFrequency(5220));
    t = recovering();
    const auto restart = t.generation;
    t.invalidate();
    t.requestedFreq = 2437;
    assert(t.beginMac(b) == MacChange::Apply);
    t.endMac(b);
    t.complete(restart, false);
    assert(!t.ticket() && t.startFrequency(5220) == 2437);
}

static void testAwdlSyncPostSequence() {
    const uint8_t src[6] = {2,1,2,3,4,5};
    uint8_t frame[512] = {};
    uint16_t next = 0xffff;
    AwdlBuildActionParams p{};
    p.srcMac = src;
    p.subtype = kAwdlSubtypeMif;
    const uint32_t len = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    assert(len >= kAwdl80211MgmtHdr);
    unsigned attempts = 0;
    auto refused = [&] {
        ++attempts;
        // IEEE 802.11 Sequence Control uses bits 4..15. No fragments here.
        assert(frame[22] == 0xf0 && frame[23] == 0xff);
        return false;
    };
    assert(!postAwdlSyncFrame(next, frame, 23, refused) && !attempts);
    for (unsigned i = 0; i < 4096; ++i) assert(!postAwdlSyncFrame(next, frame, len, refused));
    assert(attempts == 4096 && next == 0xffff);
    assert(postAwdlSyncFrame(next, frame, len, [] { return true; }) && next == 0);
    // A data frame takes sequence 0 before the next periodic frame.
    assert(__atomic_fetch_add(&next, 1u, __ATOMIC_RELAXED) == 0);
    p.subtype = kAwdlSubtypePsf;
    const auto psf = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    assert(postAwdlSyncFrame(next, frame, psf, [&] {
        return frame[22] == 0x10 && frame[23] == 0;
    }));
    assert(next == 2);
}

static void testAwdlReentrantDisable() {
    uint64_t published = 0;
    bool enabled = false, active = true;
    int calls = 0;
    auto init = [&](bool up) { assert(!enabled && !up); active = up; };
    opd_awdl_link_enable(&enabled, init);
    assert(enabled && !active);
    auto update = [&](bool up) {
        ++calls;
        assert(opd_awdl_link_current(&published) == 0);
        if (calls == 1) {
            // disable and re-enable both finished before the original UP.
            enabled = false;
            __atomic_store_n(&published, 0, __ATOMIC_RELEASE);
            opd_awdl_link_enable(&enabled, init);
        }
        active = up;
        return true;
    };
    assert(!opd_awdl_link_up(&published, 7, update));
    assert(!opd_awdl_link_current(&published) && !active && calls == 2);
    assert(opd_awdl_link_up(&published, 7, update));
    assert(opd_awdl_link_current(&published) == 7 && active && calls == 3);
    opd_awdl_link_enable(&enabled, init);
    assert(active); // duplicate enable must not retract a published link
    __atomic_store_n(&published, 0, __ATOMIC_RELEASE);
    assert(!opd_awdl_link_up(&published, 8, [](bool) { return false; }));
    assert(!opd_awdl_link_current(&published));
}

void test_vdev_guard_and_mac_country() {
    assert(isAllowedAwdlVdevType(kWmiVdevTypeAp));
    assert(!isAllowedAwdlVdevType(kWmiVdevTypeIbss));
    assert(!isAllowedAwdlVdevType(kWmiVdevTypeOcb));
    assert(!isAllowedAwdlVdevType(2u));

    const uint8_t en0[6] = { 0xd2, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    uint8_t awdl[6] = {};
    opd_awdl_derive_mac(en0, awdl);
    uint8_t inPlace[6];
    memcpy(inPlace, en0, 6);
    opd_awdl_derive_mac(inPlace, inPlace);
    assert(!memcmp(inPlace, awdl, 6));
    assert(awdl[0] == 0xd6u && (awdl[0] & 0x03u) == 0x02u); // local unicast, distinct from en0
    assert(memcmp(awdl + 1, en0 + 1, 5u) == 0);

    uint8_t seq[16] = {};
    uint8_t pri = 0u, sec = 0u;
    fillCountryChanSeq("CN", seq, &pri, &sec);
    assert(pri == 149u && sec == 6u && seq[0] == 149u && seq[8] == 6u);
    {
        uint32_t priSlots = 0u, zeroSlots = 0u;
        for (uint32_t s = 0u; s < 16u; ++s) {
            if (seq[s] == 149u) priSlots++;
            else if (seq[s] == 0u) zeroSlots++;
        }
        assert(priSlots == 11u && zeroSlots == 4u); // Apple MCC-balanced 11/16 pri + 4/16 en0 MCC + slot 8 sec
    }
    assert(chanToFreqMhz(149u) == 5745u && freqMhzToChan(5745u) == 149u);
    assert(chanToFreqMhz(6u) == 2437u && freqMhzToChan(2437u) == 6u);
    assert(chanToFreqMhz(44u) == 5220u && freqMhzToChan(5220u) == 44u);

    fillCountryChanSeq("US", seq, &pri, &sec);
    assert(pri == 44u && sec == 149u);
    fillCountryChanSeq("DE", seq, &pri, &sec);
    assert(pri == 44u && sec == 6u);
}

void test_action_frame_roundtrip_and_apple_sample() {
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    const uint8_t peerMac[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };

    AwdlBuildActionParams p{};
    p.subtype         = kAwdlSubtypePsf;
    p.srcMac          = peerMac;
    p.seq80211        = 42u;
    p.phyTxTimeUs     = 0x12345678u;
    p.targetTxTimeUs  = 0x12345600u;
    p.masterChan      = 149u;
    p.nextAwChan      = 149u;
    p.nextAwSeq       = 77u;
    fillCountryChanSeq("CN", p.chanSeq, nullptr, nullptr);
    memcpy(p.topMaster, peerMac, 6u);
    p.topMasterMetric = 440u; // typical real Mac election metric
    p.selfMetric      = 440u;
    p.distToMaster    = 0u;
    p.masterCounter   = 5u;

    uint8_t frame[512] = {};
    uint32_t flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    assert(flen > 150u && flen < sizeof(frame));
    assert(isAwdlActionFrame80211(frame, flen));
    assert(memcmp(frame + 16u, kAwdlBssid, 6u) == 0);

    ParsedAwdlAction parsed{};
    AwdlDropCounters drops{};
    assert(parseAwdlActionBody(frame + kAwdl80211MgmtHdr, flen - kAwdl80211MgmtHdr,
                               frame + 10u, frame + 16u, &parsed, &drops));
    assert(parsed.valid && parsed.subtype == kAwdlSubtypePsf && parsed.version == 0x10u);
    {
        ParsedAwdlAction bad{};
        assert(parseAwdlActionBody(frame+24, flen-25, peerMac, kAwdlBssid, &bad));
        assert(!bad.complete);
    }
    assert(parsed.phyTxTime == 0x12345678u && parsed.targetTxTime == 0x12345600u);
    assert(parsed.hasSyncParams && parsed.masterChan == 149u && parsed.nextAwSeq == 77u);
    assert(parsed.hasChanSeq && parsed.chanSeqEncoding == kChanEncOpClass);
    assert(parsed.chanSeq[0] == 149u && parsed.chanSeq[8] == 6u);
    assert(parsed.hasElection && parsed.topMasterMetric == 440u && parsed.selfMetric == 440u);
    assert(memcmp(parsed.topMaster, peerMac, 6u) == 0);
    assert(parsed.hasVersion && parsed.peerVer == 0x42u && parsed.devClass == 0x01u);
    assert(drops.afTruncTlv == 0u && drops.afBadOui == 0u);

    // Verify exact Apple/OWL TLV wire IDs and lengths inside emitted frame body:
    //   TLV 0x04 SyncParams = 73 B, TLV 0x05 ElectionV1 = 21 B, TLV 0x12 ChanSeq = 41 B, TLV 0x18 ElectionV2 = 40 B, TLV 0x0c DataPath = 15 B
    {
        const uint8_t *b = frame + kAwdl80211MgmtHdr;
        uint32_t blen = flen - kAwdl80211MgmtHdr;
        uint32_t pos = kAwdlAfHdrLen;
        bool sawSync = false, sawEl1 = false, sawCs = false, sawEl2 = false, sawDp = false;
        while (pos + 3u <= blen) {
            uint8_t t = b[pos];
            uint16_t l = rdLe16(b + pos + 1u);
            if (t == kTlvSyncParams)    { assert(l == 73u); sawSync = true; }
            if (t == kTlvElectionV1)    { assert(l == 21u); sawEl1  = true; }
            if (t == kTlvChanSeq)       { assert(l == 41u && b[pos + 4u] == kChanEncOpClass); sawCs = true; }
            if (t == kTlvElectionV2)    { assert(l == 40u); sawEl2  = true; }
            if (t == kTlvDataPathState) { assert(l == 15u); sawDp   = true; }
            pos += 3u + l;
        }
        assert(sawSync && sawEl1 && sawCs && sawEl2 && sawDp);
    }

    // Regression: parse exact real macOS 27 Host Mac MIF SyncParams (73B, legacy enc=1 with 40MHz ch54->56, ch151->149)
    {
        uint8_t realMif[16 + 3 + 73] = {
            0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x03, 0x00,
            0x15, 0x3d, 0xda, 0xaf, 0x81, 0x3c, 0xda, 0xaf,
            0x04, 0x49, 0x00,
            0x95, 0x1a, 0x00, 0x00, 0x00, 0x10, 0x00, 0x6e, 0x00, 0x00, 0x18,
            0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x03, 0x03, 0x03, 0x03,
            0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd, 0x04, 0x00, 0x8a, 0x08, 0x00, 0x00,
            0x0f, 0x01, 0x00, 0x03, 0xff, 0xff,
            0x1e, 0x36, 0x00, 0x00, 0x1d, 0x97, 0x00, 0x00, 0x00, 0x00, 0x1d, 0x97,
            0x00, 0x00, 0x00, 0x00, 0x11, 0x06, 0x00, 0x00, 0x1d, 0x97
        };
        ParsedAwdlAction rp{};
        assert(parseAwdlActionBody(realMif, sizeof(realMif), peerMac, kAwdlBssid, &rp, &drops));
        assert(rp.hasSyncParams && rp.masterChan == 149u && rp.nextAwSeq == 0x088au && rp.txDownCounter == 0x001au);
        assert(rp.hasChanSeq && rp.chanSeq[0] == 56u && rp.chanSeq[2] == 149u && rp.chanSeq[8] == 6u && rp.chanSeq[10] == 149u);
    }

    // Truncated TLV must increment counter and never OOB
    uint8_t bad[24] = { 0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x00, 0x00,
                        0,0,0,0, 0,0,0,0,
                        0x04, 0xff, 0x00, 0x01, 0x02 }; // claims len=255 with only 2B left
    ParsedAwdlAction paBad{};
    assert(parseAwdlActionBody(bad, sizeof(bad), peerMac, kAwdlBssid, &paBad, &drops));
    assert(drops.afTruncTlv == 1u);

    // Self-loop action frame dropped cleanly
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    assert(st.onRxActionBody(frame + 24u, flen - 24u, selfMac, kAwdlBssid, -35, 5745u, 1000000ULL, 1000u) == nullptr);
    assert(st.drops.afSelfLoop == 1u);
}

void test_raw80211_ethernet_roundtrip() {
    // Build synthetic IPv6 ICMPv6 echo request Ethernet frame
    uint8_t eth[14 + 48] = {};
    const uint8_t da[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    const uint8_t sa[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    memcpy(eth + 0u, da, 6u);
    memcpy(eth + 6u, sa, 6u);
    eth[12] = 0x86u; eth[13] = 0xddu; // IPv6
    eth[14] = 0x60u; // IPv6 version 6
    for (uint32_t i = 15u; i < sizeof(eth); ++i) eth[i] = static_cast<uint8_t>(i ^ 0x5au);

    uint8_t raw[256] = {};
    AwdlDropCounters drops{};
    uint32_t rawLen = encapEthToAwdlRaw80211(eth, sizeof(eth), kAwdlBssid, 123u, 9u, raw, sizeof(raw), &drops);
    assert(rawLen == kAwdlRawDataHdrLen + 48u);
    assert(raw[0] == 0x88u && raw[1] == 0x00u); // QoS Data, ToDS=0 FromDS=0
    assert(memcmp(raw + 16u, kAwdlBssid, 6u) == 0);
    assert(memcmp(raw + 26u, kAwdlLlcSnap, 8u) == 0);
    assert(raw[34] == 0x03u && raw[35] == 0x04u);

    uint8_t outEth[256] = {};
    uint32_t outLen = decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops);
    assert(outLen == sizeof(eth));
    assert(memcmp(outEth, eth, sizeof(eth)) == 0);

    // Non-AWDL LLC rejected with drop counter
    raw[30] = 0x99u;
    assert(decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops) == 0u);
    assert(drops.dataRxBadLlc == 1u);

    // ToDS=1 infrastructure frame rejected
    raw[30] = kAwdlLlcSnap[4];
    raw[1] = 0x01u;
    assert(decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops) == 0u);
    assert(drops.dataRxBadDs == 1u);
}

void test_tsf_clock_and_wrap() {
    AwdlTsfClock clk{};
    // Calibrate at TSF = 0x00000001_ffffff00 us (256 us before 32-bit wrap!)
    clk.calibrate(0x00000001ffffff00ULL, 1000000ULL, 19200000ULL);
    // +19200 ticks = +1000 us -> crosses 32-bit boundary to 0x00000002_000002e8
    uint64_t nowTsf = clk.nowTsfUs(1019200ULL);
    assert(nowTsf == 0x00000002000002e8ULL);

    // Reconstruct RX TSF from l32 just before and after wrap
    uint64_t rxBefore = AwdlTsfClock::reconstructRxTsf64(0xffffff80u, nowTsf);
    assert(rxBefore == 0x00000001ffffff80ULL);
    uint64_t rxAfter = AwdlTsfClock::reconstructRxTsf64(0x00000300u, nowTsf);
    assert(rxAfter == 0x0000000200000300ULL);

    uint8_t seq[16] = {};
    fillCountryChanSeq("CN", seq, nullptr, nullptr);
    assert(AwdlTsfClock::slotIndex(0ULL) == 0u);
    assert(AwdlTsfClock::activeChanForTsf(0ULL, seq, 149u) == 149u);
    assert(AwdlTsfClock::slotIndex(8ULL * kAwdlSlotUs) == 8u);
    assert(AwdlTsfClock::activeChanForTsf(8ULL * kAwdlSlotUs, seq, 149u) == 6u);
}

void test_election_and_lru_peer_table() {
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    assert(st.isMaster && st.topMasterMetric == 60u);

    // Peer 1 (metric 440) outranks self -> becomes topMaster, dist=1
    uint8_t mac1[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0x01 };
    AwdlBuildActionParams p{};
    p.srcMac = mac1;
    memcpy(p.topMaster, mac1, 6u);
    p.topMasterMetric = 440u;
    p.selfMetric = 440u;
    fillCountryChanSeq("CN", p.chanSeq, nullptr, nullptr);

    uint8_t frame[512] = {};
    uint32_t flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    bool wasNew = false;
    auto *e1 = st.onRxActionBody(frame + 24u, flen - 24u, mac1, kAwdlBssid, -32, 5745u, 5000000ULL, 1000u, nullptr, &wasNew);
    assert(e1 && wasNew && !st.isMaster && st.topMasterMetric == 440u && st.distToMaster == 1u);
    assert(memcmp(st.topMaster, mac1, 6u) == 0);

    // Fill 16 more peers to exercise bounded 16-slot LRU eviction (zero leak!)
    for (uint32_t i = 2u; i <= 18u; ++i) {
        uint8_t pm[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, static_cast<uint8_t>(i) };
        p.srcMac = pm;
        memcpy(p.topMaster, pm, 6u);
        p.topMasterMetric = 100u + i;
        flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
        uint8_t evMac[6] = {};
        bool evicted = false;
        assert(st.onRxActionBody(frame + 24u, flen - 24u, pm, kAwdlBssid, -50, 5745u, 5000000ULL + i * 1000u,
                                 1000u + i * 100u, nullptr, nullptr, evMac, &evicted) != nullptr);
        if (i == 17u) {
            assert(evicted && memcmp(evMac, mac1, 6u) == 0); // oldest peer (mac1) evicted!
        }
    }
    assert(st.activePeerCount() == kAwdlMaxPeers);
    assert(st.drops.peerTableEvict == 2u);
    // Now highest remaining peer is #18 (metric 118)
    assert(!st.isMaster && st.topMasterMetric == 118u);

    // Expire all peers after timeout -> election falls back cleanly to self
    uint8_t expired[kAwdlMaxPeers][6] = {};
    uint32_t nExp = st.expirePeers(100000u, kAwdlPeerTimeoutMs, expired, kAwdlMaxPeers);
    assert(nExp == kAwdlMaxPeers && st.activePeerCount() == 0u);
    assert(st.isMaster && memcmp(st.topMaster, selfMac, 6u) == 0);
}

static void useLongAwdlPeriod(uint8_t *frame) {
    auto *sync = frame + kAwdl80211MgmtHdr + kAwdlAfHdrLen;
    assert(sync[0] == kTlvSyncParams);
    wrLe16(sync + 3 + 5, 32); // non-default AW period, 2 AWs per presence window
    sync[3 + 27] = 2;
}

static void testAwdlPeerActivityExpiry() {
    const uint8_t local[6] = {2,0,0,0,0,1}, phone[6] = {2,0,0,0,0,2};
    AwdlEngineState st{};
    st.init(local);
    AwdlBuildActionParams p{};
    p.srcMac = phone;
    memcpy(p.topMaster, phone, 6);
    p.topMasterMetric = 440;
    p.phyTxTimeUs = 5000050;
    p.chanSeq[0] = 149;
    uint8_t frame[512] = {};
    const auto len = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    assert(len > kAwdl80211MgmtHdr + kAwdlAfHdrLen);
    auto hear = [&](uint64_t ms, uint32_t bytes) {
        return st.onRxActionBody(frame + kAwdl80211MgmtHdr, bytes, phone, kAwdlBssid,
                                 -32, 5745, ms * 1000, ms);
    };
    uint8_t gone[kAwdlMaxPeers][6] = {};
    auto sweep = [&](uint64_t ms) {
        return st.expirePeers(ms, kAwdlPeerTimeoutMs, gone, kAwdlMaxPeers);
    };
    const auto body = len - kAwdl80211MgmtHdr;
    st.notePeerUnicastRx(phone, 999);
    assert(!st.findPeer(phone)); // data alone cannot create a listing
    auto *peer = hear(1000, body);
    assert(peer && !st.isMaster && st.hasMasterSyncPhase && st.isPeerSparseOnChan(phone, 149));
    assert(sweep(999) == 0 && sweep(20999) == 0 && peer->hasSyncPhase);

    // A unicast renews presence, but does not refresh the advertised schedule.
    st.notePeerUnicastRx(phone, 20999);
    assert(sweep(21000) == 0 && st.findPeer(phone) == peer);
    assert(peer->lastSeenMs == 1000 && st.isPeerRecentlyRx(phone, 21000));
    assert(!peer->hasSyncPhase && !peer->hasChanSeq && !st.countPeerChanSlots(phone, 149));
    assert(st.isMaster && !st.hasMasterSyncPhase && st.masterTsfOffsetUs == 0);
    assert(sweep(40998) == 0 && !st.isPeerRecentlyRx(phone, 40998));
    assert(sweep(40999) == 1 && !memcmp(gone[0], phone, 6));
    assert(!st.findPeer(phone) && sweep(41000) == 0);

    // Reuse starts clean. After aging, only fresh schedule information restores sync.
    peer = hear(50000, body);
    assert(peer && !peer->lastUnicastRxMs && peer->hasSyncPhase);
    st.notePeerUnicastRx(phone, 69000);
    assert(sweep(70000) == 0);
    assert(hear(71000, kAwdlAfHdrLen) == peer && st.isMaster && !peer->hasChanSeq && !peer->hasSyncPhase);
    assert(hear(72000, body) == peer && !st.isMaster && peer->hasChanSeq && peer->hasSyncPhase);
    assert(sweep(91999) == 0 && sweep(92000) == 1);

    // A relay can still advertise the same master. Its own anchor remains
    // usable, but it did not supply the direct master's clock.
    const uint8_t relay[6] = {2,0,0,0,0,3};
    useLongAwdlPeriod(frame);
    assert(hear(100000, body) && st.hasMasterSyncPhase);
    assert(st.masterAwPeriodTu == 32 && st.masterPresenceMode == 2);
    auto *other = st.onRxActionBody(frame + kAwdl80211MgmtHdr, body, relay, kAwdlBssid,
                                    -34, 5745, 119000000, 119000);
    assert(other && st.hasMasterSyncPhase);
    st.notePeerUnicastRx(phone, 119999);
    assert(sweep(120000) == 0 && other->hasSyncPhase && other->hasChanSeq);
    assert(!st.isMaster && !memcmp(st.topMaster, phone, 6) && !memcmp(st.syncAddr, relay, 6));
    assert(!st.hasMasterSyncPhase && st.masterTsfOffsetUs == 0);
    assert(st.masterAwPeriodTu == kAwdlAwPeriodTu && st.masterPresenceMode == 4);
    assert(hear(121000, body) && st.hasMasterSyncPhase);
    assert(sweep(139000) == 1 && !memcmp(gone[0], relay, 6) && st.hasMasterSyncPhase);
    assert(st.masterAwPeriodTu == 32 && st.masterPresenceMode == 2);
}

static void testAwdlPeerActivityEviction(bool active) {
    const uint8_t local[6] = {2,0,0,0,1,0}, phone[6] = {2,0,0,0,0,1};
    const uint8_t master[6] = {2,0,0,0,0,2}, relay[6] = {2,0,0,0,0,3};
    AwdlEngineState st{};
    st.init(local);
    sheng_awdl_nodes nodes{};
    sheng_awdl_nodes_down(&nodes, 1);
    opd_awdl_status list{};
    list.enabled = 1;
    AwdlBuildActionParams p{};
    p.phyTxTimeUs = 111000;
    uint8_t frame[512] = {}, evicted[6] = {};
    for (uint8_t i = 1; i <= kAwdlMaxPeers + 1; ++i) {
        const uint8_t mac[6] = {2,0,0,0,0,i};
        p.srcMac = mac;
        memcpy(p.topMaster, i == 3 ? master : mac, 6);
        p.topMasterMetric = (i == 2 || i == 3) ? 440 : 60;
        const auto len = buildAwdlActionFrame80211(frame, sizeof(frame), p);
        assert(len > kAwdl80211MgmtHdr);
        if (i == 2) useLongAwdlPeriod(frame);
        if (i == 17) {
            assert(st.hasMasterSyncPhase && st.masterTsfOffsetUs == 9000);
            assert(st.masterAwPeriodTu == 32 && st.masterPresenceMode == 2);
            if (active) st.notePeerUnicastRx(phone, 116);
        }
        bool replaced = false;
        assert(st.onRxActionBody(frame + kAwdl80211MgmtHdr, len - kAwdl80211MgmtHdr, mac,
                                 kAwdlBssid, -40, 5745, (100 + i) * 1000, 100 + i,
                                 nullptr, nullptr, evicted, &replaced));
        assert(replaced == (i == 17));
        if (replaced) {
            sheng_awdl_nodes_update(&nodes, &list);
            for (unsigned j = 0; j < list.peer_count; ++j)
                assert(sheng_awdl_nodes_claim(&nodes, list.peers[j].mac));
            assert(!nodes.event_count);
        } else {
            memcpy(list.peers[list.peer_count++].mac, mac, 6);
        }
        sheng_awdl_nodes_listed(&nodes, mac, replaced ? evicted : nullptr);
        postAwdlNode(nodes, mac, true); // Registration precedes the next snapshot.
    }
    const auto *victim = active ? master : phone;
    assert(nodes.event_count == 1 && nodes.events[0].kind == SHENG_AWDL_NODE_ABSENT);
    assert(!memcmp(nodes.events[0].mac, victim, 6));
    assert(!memcmp(evicted, victim, 6) && !st.findPeer(victim));
    assert(st.findPeer(active ? phone : master) && st.activePeerCount() == 16 && st.drops.peerTableEvict == 1);
    assert(!memcmp(st.topMaster, master, 6) && !memcmp(st.syncAddr, active ? relay : master, 6));
    assert(st.findPeer(relay) && st.findPeer(relay)->hasSyncPhase);
    if (active) {
        assert(!st.hasMasterSyncPhase && st.masterTsfOffsetUs == 0);
        assert(st.masterAwPeriodTu == kAwdlAwPeriodTu && st.masterPresenceMode == 4);
    } else {
        assert(st.hasMasterSyncPhase && st.masterTsfOffsetUs == 9000);
        assert(st.masterAwPeriodTu == 32 && st.masterPresenceMode == 2);
    }
}

static void testMissedSync() {
    struct Client {
        uint8_t ring[4096] = {};
        opd_awdl_iouc_ring_state state{};
        OpdAwdlIoucWriter writer{};
        bool sync(uint32_t role, bool retry) {
            return writer.push(ring, sizeof(ring), &state, 46, &role, sizeof(role), 1, 2, retry);
        }
    } slow, fast;
    // Only the slow client lacks space for a 48 + 4 byte event.
    slow.state = {0, 4080};
    assert(!slow.sync(1, false) && fast.sync(1, false));
    assert(!slow.sync(1, true) && !fast.sync(1, true));
    assert(slow.writer.missedSync && !fast.writer.missedSync && fast.writer.sequence == 1);
    slow.state.read_offset = slow.state.write_offset;
    // The Action frame goes first. A later snapshot supplies the current role.
    uint8_t af[88] = {};
    assert(slow.writer.push(slow.ring, sizeof(slow.ring), &slow.state, 48, af, sizeof(af), 1, 2, false));
    assert(slow.state.write_offset == 136 && slow.writer.missedSync);
    assert(slow.sync(2, true) && !slow.sync(2, true));
    uint32_t role;
    memcpy(&role, slow.ring + 136 + 48, sizeof(role));
    assert(role == 2 && !slow.writer.missedSync && slow.writer.sequence == 2);

    // No new peer or snapshot after 1 -> 2 -> 1. The final 52-byte event
    // fits only on the fast pipe. A later sweep may catch up the slow one.
    slow = {};
    fast = {};
    AwdlPublished p{};
    p.up = 7;
    for (uint8_t role : {1, 2}) {
        assert(slow.sync(role, false) && fast.sync(role, false));
    }
    slow.state = {0, 4080};
    p.role = 1;
    assert(!slow.sync(1, false) && fast.sync(1, false));
    auto sweep = [&](uint64_t ticket, uint64_t linked, bool master) {
        if (!p.canRetrySync(ticket, linked, master)) return;
        slow.sync(p.role, true);
        fast.sync(p.role, true);
    };
    sweep(7, 7, false); // still full
    slow.state.read_offset = slow.state.write_offset;
    sweep(0, 7, false); // frozen or revoked
    sweep(7, 0, false); // detached
    sweep(8, 8, false); // next generation
    sweep(7, 7, true);  // a more recent election awaits publication
    assert(slow.writer.sequence == 2 && slow.writer.missedSync);
    sweep(7, 7, false);
    sweep(7, 7, false);
    memcpy(&role, slow.ring + 48, sizeof(role));
    assert(role == 1 && !slow.writer.missedSync);
    assert(slow.writer.sequence == 3 && fast.writer.sequence == 3);
    p.role = 0; // interrupted publication
    assert(!p.canRetrySync(7, 7, false));
    p.up = 0;
    assert(!p.canRetrySync(0, 0, false));

    // OFF replaces a missed positive. Its final attempt is consumed even on failure.
    slow.state = {0, 4080};
    assert(!slow.sync(1, false) && !slow.sync(0, false));
    assert(slow.writer.missedSync && !slow.sync(0, true) && !slow.writer.missedSync);
    slow.state.read_offset = slow.state.write_offset;
    assert(!slow.sync(0, true) && slow.sync(2, false));
    slow.state = {0, 4080};
    assert(!slow.sync(0, false));
    slow.state.read_offset = slow.state.write_offset;
    assert(slow.sync(0, true) && !slow.sync(0, true));
}

void test_iouc_ring_and_core_ioctls() {
    // 1. Verify 64 KiB IOUC event pipe ring writer (48B meta, wrap padding, bad read_offset guard)
    static uint8_t ring[OPD_AWDL_IOUC_RING_BYTES];
    memset(ring, 0, sizeof(ring));
    volatile opd_awdl_iouc_ring_state rstate = { 0u, 0u };
    uint16_t seq = 0u;
    uint32_t avail = 1u;
    assert(opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq,
                                    SHENG_A80211_EV_DRIVER_AVAILABLE, "awdl0",
                                    &avail, sizeof(avail), 123u, 456u) == 1);
    assert(seq == 1u && rstate.write_offset == 52u);
    opd_awdl_iouc_event_meta meta{};
    memcpy(&meta, ring, sizeof(meta));
    assert(meta.state == OPD_AWDL_IOUC_STATE_VALID && meta.event_code == SHENG_A80211_EV_DRIVER_AVAILABLE &&
           meta.payload_length == 4u && strcmp(meta.ifname, "awdl0") == 0);
    // Corrupted unaligned userspace read_offset must be safely rejected
    rstate.read_offset = 3u;
    assert(opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq, 46u, "awdl0", &avail, 4u, 1u, 2u) == 0);

    // 2. Verify Opd2515WifiAwdlCore.h IOCTL dispatch + EV_AWDL_AF_RX + ND6ALT + sleep quiesce
    auto *core = new sheng_awdl_ioctl_state();
    const uint8_t primaryMac[6] = { 0xd2, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    sheng_awdl_state_init(core, primaryMac);
    assert(core->mac[0] == 0xd6u);

    struct MockOps {
        int cfgCalls = 0, cfgResult = 0, sleepCalls = 0, syncEvents = 0;
        int requested = -1;
        uint32_t role = 0;
        opd_awdl_status st{};
    } mock;
    sheng_awdl_ops ops{};
    ops.ctx = &mock;
    ops.configure = [](void *c, int en, uint32_t mode) -> int {
        auto *m = static_cast<MockOps *>(c);
        assert(mode == (en ? 1u : 0u));
        m->cfgCalls++;
        m->requested = en;
        return m->cfgResult; // Queue admission and hardware readiness are independent.
    };
    ops.status_get = [](void *c, opd_awdl_status *out) { *out = static_cast<MockOps *>(c)->st; };
    ops.sleep_quiesce = [](void *c) { static_cast<MockOps *>(c)->sleepCalls++; };
    ops.post_event = [](void *c, uint32_t code, const void *payload, size_t len) {
        if (code != 46u) return;
        assert(len == 4u && payload);
        auto *m = static_cast<MockOps *>(c);
        memcpy(&m->role, payload, 4u);
        ++m->syncEvents;
    };
    const sheng_awdl_errnos errnos = { 22, 45 };

    // NAN IOCTLs must be rejected with EOPNOTSUPP (45)
    int32_t reqVal = 0;
    uint32_t outLen = 0u;
    assert(sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, 270, &reqVal, &outLen, nullptr, 0u) == 45);

    auto setSync = [&](uint32_t enable) {
        uint32_t words[] = { 1u, 0u, enable };
        outLen = sizeof(words);
        return sheng_awdl_handle_ioctl(core, &ops, &errnos, 1, SHENG_A80211_AWDL_SYNC_ENABLED,
                                       &reqVal, &outLen, reinterpret_cast<uint8_t *>(words), sizeof(words));
    };
    auto setValue = [&](int32_t type, int32_t value) {
        outLen = 0;
        return sheng_awdl_handle_ioctl(core, &ops, &errnos, 1, type,
                                       &value, &outLen, nullptr, 0u);
    };
    auto checkGet = [&](int32_t type, uint32_t bytes, unsigned index, uint32_t expected) {
        uint32_t words[6]{};
        outLen = sizeof(words);
        assert(sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, type, &reqVal, &outLen,
                                       reinterpret_cast<uint8_t *>(words), sizeof(words)) == 0);
        assert(outLen == bytes && words[0] == 1u && words[index] == expected);
        outLen = 0;
        reqVal = -1;
        assert(sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, type, &reqVal, &outLen, nullptr, 0u) == 0);
        assert(reqVal == static_cast<int32_t>(expected));
    };
    auto checkState = [&](uint32_t accepted, uint32_t syncState) {
        checkGet(SHENG_A80211_STATE, 8, 1, syncState ? 4u : 0u);
        checkGet(SHENG_A80211_AWDL_SYNC_ENABLED, 12, 2, accepted);
        checkGet(SHENG_A80211_AWDL_SYNC_STATE, 24, 1, syncState);
        assert(!mock.syncEvents && !mock.role);
    };

    // A rejected SET is retriable. Neither queue admission nor rejection
    // may announce a role before the worker publishes an actual link.
    mock.cfgResult = -16;
    assert(setSync(1) == 16);
    assert(mock.cfgCalls == 1);
    checkState(0, 0);
    mock.cfgResult = 0;
    assert(setSync(1) == 0 && mock.cfgCalls == 2 && mock.requested == 1);
    // Preserve the legacy scalar and wire GETs while startup is pending.
    // Synchronization events are independent of those request readbacks.
    checkState(1, 2);
    mock.requested = 0; // A manual stop can change the shared target.
    assert(setSync(1) == 0 && mock.cfgCalls == 3 && mock.requested == 1);
    mock.st.enabled = mock.st.sync_enabled = 1;
    checkState(1, 1);
    mock.st.is_master = 1;
    checkState(1, 2);

    // A new MAC resets the engine to its country defaults. SET 129 still
    // owns all configured slots, including zeros and a short sequence's tail.
    AwdlEngineState fresh{};
    const uint8_t rotated[6] = {2,1,2,3,4,5};
    fresh.init(rotated, "CN");
    memcpy(mock.st.chanseq, fresh.chanSeq, 16);
    auto checkChannels = [&](const uint8_t *expected) {
        for (uint32_t size : {24u, 400u}) {
            uint8_t bytes[400]{};
            outLen = size;
            assert(!sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, 129, &reqVal, &outLen, bytes, size));
            assert(outLen == size && bytes[0] == 1 && bytes[size == 24 ? 4 : 5] == 16);
            for (unsigned i = 0; i < 16; ++i)
                assert(bytes[size == 24 ? 8 + i : 16 + i * 12] == expected[i]);
        }
    };
    checkChannels(fresh.chanSeq); // no override
    uint8_t custom[16];
    memset(custom, 44, sizeof(custom));
    for (uint32_t size : {16u, 4u}) {
        if (size == 4) { memset(custom, 0, sizeof(custom)); custom[0] = 36; custom[2] = 6; }
        outLen = size;
        assert(!sheng_awdl_handle_ioctl(core, &ops, &errnos, 1, 129, &reqVal, &outLen, custom, size));
        checkChannels(custom);
    }

    assert(setValue(SHENG_A80211_AWDL_OPER_MODE, SHENG_AWDL_OPER_MODE_SUSPENDED) == 0 && mock.requested == 0);
    checkState(0, 0);
    assert(setValue(SHENG_A80211_AWDL_OPER_MODE, SHENG_AWDL_OPER_MODE_AUTO) == 0 && mock.requested == 1);
    mock.st = {};
    mock.cfgResult = 16;
    assert(setSync(0) == 16);
    assert(mock.cfgCalls == 6);
    checkState(1, 2); // Last successful admission. No service rollback implied.
    mock.cfgResult = 0;
    assert(setSync(0) == 0 && mock.cfgCalls == 7 && mock.requested == 0);
    mock.requested = 1; // A manual start cannot hide a subsequent system OFF.
    assert(setSync(0) == 0 && mock.cfgCalls == 8 && mock.requested == 0);
    checkState(0, 0);
    assert(setSync(1) == 0 && mock.cfgCalls == 9);
    sheng_awdl_handle_sleep(core, &ops);
    assert(mock.sleepCalls == 1);
    checkState(0, 0);
    sheng_awdl_handle_wake(core, &ops);
    checkState(0, 0);

    // EV_AWDL_AF_RX (0x48B header + body)
    opd_awdl_action_meta am{};
    const uint8_t peer[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    memcpy(am.src_mac, peer, 6u);
    memcpy(am.bssid, kAwdlBssid, 6u);
    am.rssi_dbm = -32;
    am.subtype = 0x03u;
    am.freq_mhz = 5745u;
    am.rx_ts_us = 17467593ULL;
    const uint8_t afBody[20] = { 0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x03, 0x00, 1,2,3,4,5,6,7,8, 0x15, 0x01, 0x00, 0x42 };
    uint8_t evOut[128] = {};
    size_t evOutLen = 0u;
    assert(sheng_awdl_build_af_rx_event(&am, afBody, sizeof(afBody), evOut, sizeof(evOut), &evOutLen) == 1);
    assert(evOutLen == 0x48u + sizeof(afBody));

    delete core;
}

static bool testAwdlActionAdmission() {
    // The backend returns an errno at queue admission, before asynchronous radio TX.
    struct Tx { int calls, wakes, result; size_t bytes; } tx{};
    sheng_awdl_ops ops{};
    ops.ctx = &tx;
    ops.configure = [](void *, int, uint32_t) { return 0; };
    ops.wake_worker = [](void *ctx) { ++static_cast<Tx *>(ctx)->wakes; };
    ops.tx_action = [](void *ctx, const uint8_t *dst, uint32_t, const uint8_t *body, size_t len) {
        auto &t = *static_cast<Tx *>(ctx);
        assert(dst[0] == 2 && dst[5] == 7 && len >= 20 && body[0] == 0x7f && body[19] == 0x42);
        t.bytes = len;
        ++t.calls;
        return t.result;
    };
    const sheng_awdl_errnos errors = {EINVAL, EOPNOTSUPP};
    const uint8_t mac[6] = {2,0,0,0,0,1};
    sheng_awdl_ioctl_state st{};
    auto submit = [&](int id, uint8_t *buf, uint32_t len, int result, size_t bytes, int wakes = 1) {
        sheng_awdl_state_init(&st, mac);
        tx = {0, 0, result, 0};
        int32_t value = 0;
        int rc = sheng_awdl_handle_ioctl(&st, &ops, &errors, 1, id, &value, &len, buf, len);
        assert(tx.calls == (bytes != 0) && tx.bytes == bytes && tx.wakes == wakes);
        return rc;
    };
    // SET 120 has a 20-byte peer header. OOB/CTL wraps a complete action body.
    uint8_t peer[24] = {1,0,0,0, 2,0,0,0,0,7, 0,0, 0,0,0,0, 4,0,0,0, 1,1,0,0x42};
    uint8_t oob[42] = {1,0,0,0, 2,0,0,0,0,7};
    const uint8_t action[20] = {0x7f,0,0x17,0xf2,8,0x10,3,0, 0,0,0,0, 0,0,0,0, 1,1,0,0x42};
    oob[20] = 149;
    memcpy(oob + 22, action, sizeof(action));
    const int requests[] = {120, 149, 162, 225, 342};
    const struct { int callback, expected; } cases[] = {
        {0, 0}, {-ENETDOWN, ENETDOWN}, {-ENOBUFS, ENOBUFS}, {EINVAL, EINVAL}
    };
    int failures = 0;
    for (int id : requests) {
        for (const auto &c : cases) {
            int rc = id == 120 ? submit(id, peer, sizeof(peer), c.callback, sizeof(action))
                               : submit(id, oob, sizeof(oob), c.callback, sizeof(action));
            if (rc != c.expected) {
                std::fprintf(stderr, "SET %d tx_action=%d expected=%d got=%d\n", id, c.callback, c.expected, rc);
                ++failures;
            }
        }
        uint8_t unknown[24]{};
        if (id != 120) assert(submit(id, unknown, sizeof(unknown), -ENETDOWN, 0) == 0);
    }
    // 120 prepends a 16-byte frame header. The backend rejects bodies above 1600 bytes.
    uint8_t large[20 + 2048]{};
    memcpy(large, peer, sizeof(peer));
    // The last two requests do not fit in the 2048-byte action staging buffer.
    const uint16_t lengths[] = {1584, 1585, 2032, 2033, 2048};
    for (uint16_t size : lengths) {
        const uint16_t valueLen = size - 3;
        memcpy(large + 16, &size, sizeof(size));
        memcpy(large + 21, &valueLen, sizeof(valueLen));
        const bool staged = size <= 2032;
        const int rc = submit(120, large, 20 + size, size == 1584 ? 0 : -EINVAL,
                              staged ? 16 + size : 0, staged ? 1 : 0);
        if (rc != (size == 1584 ? 0 : EINVAL)) {
            std::fprintf(stderr, "SET 120 data_len=%u got=%d\n", static_cast<unsigned>(size), rc);
            ++failures;
        }
    }
    const auto configure = ops.configure;
    ops.configure = [](void *, int, uint32_t) { return ENETDOWN; };
    assert(submit(120, large, sizeof(large), 0, 0, 0) == ENETDOWN);
    ops.configure = configure;
    large[10] = 1;
    assert(submit(120, large, sizeof(large), 0, 0, 0) == 0); // delete, no action frame
    memcpy(large, oob, sizeof(oob));
    assert(submit(162, large, 1501, -EINVAL, 0) == 0); // outside the CTL payload window
    assert(submit(151, oob + 22, sizeof(action), -ENETDOWN, 0) == 0); // template, no action TX
    peer[10] = 1;
    assert(submit(120, peer, sizeof(peer), -ENETDOWN, 0, 0) == 0); // delete
    peer[10] = peer[4] = peer[9] = 0;
    assert(submit(120, peer, sizeof(peer), -ENETDOWN, 0) == 0); // local registration
    return failures == 0;
}

void test_sui_preservation_and_sync_phase_and_rssi_guard() {
    // 1. SUI preservation on BOTH PSF and MIF with zero duplicate TLV 0x06
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    const uint8_t svcTlvs[] = {
        // TLV 0x06 (ServiceParams): len=11, flags=0, 0, 0, SUI=47 (0x002f), map=0x08080230, 2 vals
        0x06, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x2f, 0x00, 0x30, 0x02, 0x08, 0x08, 0xaa, 0xbb,
        // TLV 0x02 (ServiceResponse): dummy 4B
        0x02, 0x04, 0x00, 0xde, 0xad, 0xbe, 0xef
    };
    const uint8_t *spVal = nullptr;
    uint16_t spLen = 0u;
    assert(findAwdlTlv(svcTlvs, sizeof(svcTlvs), kTlvServiceParams, &spVal, &spLen));
    assert(spLen == 11u && spVal[3] == 0x2fu && spVal[4] == 0x00u);

    auto countTlv06 = [](const uint8_t *frm, uint32_t flen, uint16_t *outSui) -> uint32_t {
        uint32_t pos = kAwdl80211MgmtHdr + kAwdlAfHdrLen;
        uint32_t cnt = 0u;
        while (pos + 3u <= flen) {
            uint8_t tt = frm[pos];
            uint16_t tl = rdLe16(frm + pos + 1u);
            pos += 3u;
            if (pos + tl > flen) break;
            if (tt == kTlvServiceParams) {
                cnt++;
                if (outSui && tl >= 5u) *outSui = rdLe16(frm + pos + 3u);
            }
            pos += tl;
        }
        return cnt;
    };

    AwdlBuildActionParams p{};
    p.srcMac = selfMac;
    memcpy(p.topMaster, selfMac, 6u);
    memset(p.chanSeq, 149u, 16u);
    p.serviceParamsVal = spVal;
    p.serviceParamsLen = spLen;

    uint8_t buf[1024] = {};
    // PSF carries real SUI=47 exactly once!
    p.subtype = kAwdlSubtypePsf;
    uint32_t psfLen = buildAwdlActionFrame80211(buf, sizeof(buf), p);
    assert(psfLen > 100u);
    uint16_t sui = 0u;
    assert(countTlv06(buf, psfLen, &sui) == 1u && sui == 47u);

    // MIF with extraTlvs ALSO emits TLV 0x06 exactly once (never zeroed + duplicated!) AND keeps TLV 0x02!
    p.subtype = kAwdlSubtypeMif;
    p.extraTlvs = svcTlvs;
    p.extraTlvsLen = sizeof(svcTlvs);
    uint32_t mifLen = buildAwdlActionFrame80211(buf, sizeof(buf), p);
    assert(mifLen > psfLen);
    sui = 0u;
    assert(countTlv06(buf, mifLen, &sui) == 1u && sui == 47u);
    ParsedAwdlAction pm{};
    assert(parseAwdlActionBody(buf + kAwdl80211MgmtHdr, mifLen - kAwdl80211MgmtHdr, selfMac, kAwdlBssid, &pm));
    assert(pm.hasServiceParams && pm.hasServiceResp);

    // 2. Exact AW sequence tracking verified against real Boot #135 Host Mac MIF -> PSF pair:
    //    MIF at rxTsf=1010838237 (txDown=39, nextAwSeq=0xb8e9=47337) -> PSF at rxTsf=1012890573 (expected 0xb967=47463!)
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    const uint8_t hostMac[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    AwdlBuildActionParams hm{};
    hm.subtype = kAwdlSubtypeMif;
    hm.srcMac = hostMac;
    hm.phyTxTimeUs = 0xa2749d0au;
    hm.txDownCounter = 39u;
    hm.nextAwSeq = 47337u;
    hm.topMasterMetric = 510u;
    hm.selfMetric = 510u;
    memcpy(hm.topMaster, hostMac, 6u);
    memset(hm.chanSeq, 149u, 16u);
    uint8_t hfrm[512] = {};
    uint32_t hlen = buildAwdlActionFrame80211(hfrm, sizeof(hfrm), hm);
    assert(hlen > 100u);
    assert(st.onRxActionBody(hfrm + kAwdl80211MgmtHdr, hlen - kAwdl80211MgmtHdr,
                             hostMac, kAwdlBssid, -33, 5745u, 1010838237ULL, 1000ULL) != nullptr);
    assert(!st.isMaster && st.hasMasterSyncPhase && memcmp(st.topMaster, hostMac, 6u) == 0);

    uint16_t awSeq = 0u, txDown = 0u, remAw = 0u;
    uint32_t phyTx = 0u;
    st.computeSyncFields(1012890573ULL, &awSeq, &txDown, &remAw, &phyTx);
    assert(awSeq >= 47462u && awSeq <= 47464u); // real Host Mac PSF was 47463!
    assert(txDown >= 14u && txDown <= 22u);     // real Host Mac PSF was 16 TU!

    // 3. Distant weak neighbor (-89 dBm, metric 523) MUST NOT hijack topMaster or wipe hasMasterSyncPhase!
    const uint8_t farMac[6] = { 0x02, 0xa6, 0xe3, 0x32, 0xf6, 0x11 };
    AwdlBuildActionParams fm = hm;
    fm.srcMac = farMac;
    fm.topMasterMetric = 523u;
    fm.selfMetric = 523u;
    memcpy(fm.topMaster, farMac, 6u);
    uint32_t flen = buildAwdlActionFrame80211(hfrm, sizeof(hfrm), fm);
    assert(st.onRxActionBody(hfrm + kAwdl80211MgmtHdr, flen - kAwdl80211MgmtHdr,
                             farMac, kAwdlBssid, -89, 5745u, 1012900000ULL, 1200ULL) != nullptr);
    assert(!st.isMaster && memcmp(st.topMaster, hostMac, 6u) == 0);
    assert(st.hasMasterSyncPhase && st.masterTsfOffsetUs != 0);

    // 4. AW-slot-paced unicast TX check (verified against real Host Mac Infra Priority chanSeq):
    //    Host Mac seq = [56,0,149,0,0,0,0,0, 6,0,149,0,0,0,0,0]; at rxTsf=1010838237 nextAwSeq=47337 -> slot 10 (Ch 149!)
    AwdlPeerEntry *hp = st.findPeer(hostMac);
    assert(hp != nullptr);
    const uint8_t infraSeq[16] = { 56, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0 };
    memcpy(hp->chanSeq, infraSeq, 16u);
    hp->hasChanSeq = true;
    assert(st.currentChanSeqSlot(1010838237ULL, nullptr) == 10u);
    assert(st.isPeerOnChanNow(hostMac, 1010838237ULL, 149u) == true);  // slot 10 = Ch 149 -> send NOW
    assert(st.isPeerOnChanNow(hostMac, 1010838237ULL + 65536ULL, 149u) == false); // slot 11 = 0 -> DEFER!
    assert(st.isPeerOnChanNow(hostMac, 1010838237ULL + 8ULL * 65536ULL, 149u) == true); // slot 2 = Ch 149 -> send NOW!
    assert(st.isPeerOnChanNow(kAwdlBcast, 1010838237ULL + 65536ULL, 149u) == true); // multicast always immediate

    // 5. Only the accepted L2 source matters, even for an IPv6 link-local frame.
    uint8_t eth6[60] = {};
    eth6[12] = 0x86u; eth6[13] = 0xddu; eth6[14] = 0x60u;
    const uint8_t srcIp6[16] = { 0xfe,0x80, 0,0, 0,0, 0,0, 0,0,0,0xff,0xfe,0,1,2 };
    memcpy(eth6 + 22u, srcIp6, 16u);
    const uint8_t expRot[6] = { 2,0,0,0,1,2 };
    memcpy(eth6 + 6, expRot, 6);
    assert(awdlSourceMatches(eth6, sizeof(eth6), expRot));
    eth6[6] ^= 4; // stale L2
    assert(!awdlSourceMatches(eth6, sizeof(eth6), expRot));
    eth6[6] ^= 4;
    eth6[37] ^= 1; // A different IID does not authorize changing the L2 source.
    assert(awdlSourceMatches(eth6, sizeof(eth6), expRot));
    assert(!memcmp(eth6 + 6, expRot, 6));
    eth6[33] ^= 1; // a private IID has no MAC correspondence
    assert(awdlSourceMatches(eth6, sizeof(eth6), expRot));

    // 6. QoS-padded RAW 802.11 frame (2-byte HW pad after 26B QoS header) + 2-subframe QoS A-MSDU decap
    uint8_t paddedRaw[26 + 2 + 16 + 1500] = {};
    paddedRaw[0] = 0x88u; paddedRaw[1] = 0x08u; // QoS-Data + Retry
    memcpy(paddedRaw + 4u, hostMac, 6u);
    memcpy(paddedRaw + 10u, farMac, 6u);
    memcpy(paddedRaw + 16u, kAwdlBssid, 6u);
    memcpy(paddedRaw + 28u, kAwdlLlcSnap, 8u);
    paddedRaw[36] = 0x03u; paddedRaw[37] = 0x04u;
    paddedRaw[42] = 0x86u; paddedRaw[43] = 0xddu;
    paddedRaw[44] = 0x60u; paddedRaw[44 + 1499] = 0x5au;
    uint8_t outEth[1600] = {};
    AwdlDropCounters dpad = {};
    uint32_t decLen = decapAwdlRaw80211ToEth(paddedRaw, sizeof(paddedRaw), outEth, sizeof(outEth), &dpad);
    assert(decLen == 1514u);
    assert(dpad.dataRxQosPad == 1u && dpad.dataRxBadLlc == 0u);
    assert(outEth[12] == 0x86u && outEth[13] == 0xddu && outEth[14] == 0x60u && outEth[1513] == 0x5au);

    // 2-subframe A-MSDU (QoS bit 7 = 0x80): subframe 0 (len=16+10=26 -> 40B total) + subframe 1 (len=16+6=22)
    uint8_t amsdu[26 + 40 + 36] = {};
    amsdu[0] = 0x88u; amsdu[1] = 0x00u; amsdu[24] = 0x80u;
    // Subframe 0 at offset 26
    memcpy(amsdu + 26u + 0u, hostMac, 6u);
    memcpy(amsdu + 26u + 6u, farMac, 6u);
    amsdu[26u + 12u] = 0x00u; amsdu[26u + 13u] = 26u;
    memcpy(amsdu + 26u + 14u, kAwdlLlcSnap, 8u);
    amsdu[26u + 22u] = 0x03u; amsdu[26u + 23u] = 0x04u;
    amsdu[26u + 28u] = 0x86u; amsdu[26u + 29u] = 0xddu;
    amsdu[26u + 30u] = 0xaau;
    // Subframe 1 at offset 26 + 40 = 66
    memcpy(amsdu + 66u + 0u, farMac, 6u);
    memcpy(amsdu + 66u + 6u, hostMac, 6u);
    amsdu[66u + 12u] = 0x00u; amsdu[66u + 13u] = 22u;
    memcpy(amsdu + 66u + 14u, kAwdlLlcSnap, 8u);
    amsdu[66u + 22u] = 0x03u; amsdu[66u + 23u] = 0x04u;
    amsdu[66u + 28u] = 0x08u; amsdu[66u + 29u] = 0x06u;
    amsdu[66u + 30u] = 0xbbu;
    AwdlDropCounters damsdu = {};
    uint32_t lens[2] = {};
    uint8_t  firstBytes[2] = {};
    uint32_t cnt = 0u;
    uint32_t em = decapAwdlRaw80211Multi(amsdu, sizeof(amsdu), outEth, sizeof(outEth), &damsdu,
        [&](const uint8_t *e, uint32_t l) {
            assert(cnt < 2u);
            lens[cnt] = l;
            firstBytes[cnt] = e[14];
            cnt++;
        });
    assert(em == 2u && cnt == 2u && damsdu.dataRxAmsdu == 2u && damsdu.dataRxBadLlc == 0u);
    assert(lens[0] == 24u && firstBytes[0] == 0xaau);
    assert(lens[1] == 20u && firstBytes[1] == 0xbbu);

    // 7. Real Boot #139 Apple MacBook Pro QoS-Data frames with 8B outer RFC-1042 SNAP+Length + 4B FCS:
    //    RAW BAD #1: len=1554 fc=8808 qos=0000 h24..47: 00 00 aa aa 03 00 00 00 05 ec aa aa 03 00 17 f2 08 00 03 04 04 00 00 00
    //    RAW BAD #2: len=194  fc=8808 qos=0000 h24..47: 00 00 aa aa 03 00 00 00 00 9c aa aa 03 00 17 f2 08 00 03 04 05 00 00 00
    uint8_t outer1554[1554] = {};
    outer1554[0] = 0x88u; outer1554[1] = 0x08u; // QoS-Data + Retry
    memcpy(outer1554 + 4u, hostMac, 6u);
    memcpy(outer1554 + 10u, farMac, 6u);
    memcpy(outer1554 + 16u, kAwdlBssid, 6u);
    outer1554[24] = 0x00u; outer1554[25] = 0x00u; // QoS ctrl
    const uint8_t rfc1516[8] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x05, 0xec };
    memcpy(outer1554 + 26u, rfc1516, 8u);
    memcpy(outer1554 + 34u, kAwdlLlcSnap, 8u);
    outer1554[42] = 0x03u; outer1554[43] = 0x04u; outer1554[44] = 0x04u;
    outer1554[48] = 0x86u; outer1554[49] = 0xddu;
    outer1554[50] = 0x60u; outer1554[50 + 1499] = 0x7eu;
    outer1554[1550] = 0xde; outer1554[1551] = 0xad; outer1554[1552] = 0xbe; outer1554[1553] = 0xef; // 4B FCS

    uint8_t outer194[194] = {};
    outer194[0] = 0x88u; outer194[1] = 0x08u;
    memcpy(outer194 + 4u, hostMac, 6u);
    memcpy(outer194 + 10u, farMac, 6u);
    memcpy(outer194 + 16u, kAwdlBssid, 6u);
    const uint8_t rfc156[8] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x00, 0x9c };
    memcpy(outer194 + 26u, rfc156, 8u);
    memcpy(outer194 + 34u, kAwdlLlcSnap, 8u);
    outer194[42] = 0x03u; outer194[43] = 0x04u; outer194[44] = 0x05u;
    outer194[48] = 0x86u; outer194[49] = 0xddu;
    outer194[50] = 0x60u; outer194[50 + 139] = 0x42u;

    AwdlDropCounters douter = {};
    uint32_t oLen1 = decapAwdlRaw80211ToEth(outer1554, sizeof(outer1554), outEth, sizeof(outEth), &douter);
    assert(oLen1 == 1514u && douter.dataRxOuterSnap == 1u && douter.dataRxBadLlc == 0u);
    assert(outEth[12] == 0x86u && outEth[13] == 0xddu && outEth[14] == 0x60u && outEth[1513] == 0x7eu);
    uint32_t oLen2 = decapAwdlRaw80211ToEth(outer194, sizeof(outer194), outEth, sizeof(outEth), &douter);
    assert(oLen2 == 154u && douter.dataRxOuterSnap == 2u && douter.dataRxBadLlc == 0u);
    assert(outEth[14] == 0x60u && outEth[153] == 0x42u);

    // 8. Direct RAW IPv6 frame with trailing 4-byte 802.11 FCS must trim cleanly to 1514B Ethernet
    uint8_t rawIp6Fcs[24 + 16 + 1500 + 4] = {};
    rawIp6Fcs[0] = 0x08u; rawIp6Fcs[1] = 0x00u;
    memcpy(rawIp6Fcs + 4u, hostMac, 6u);
    memcpy(rawIp6Fcs + 10u, farMac, 6u);
    memcpy(rawIp6Fcs + 16u, kAwdlBssid, 6u);
    memcpy(rawIp6Fcs + 24u, kAwdlLlcSnap, 8u);
    rawIp6Fcs[32] = 0x03u; rawIp6Fcs[33] = 0x04u;
    rawIp6Fcs[38] = 0x86u; rawIp6Fcs[39] = 0xddu;
    rawIp6Fcs[40] = 0x60u;
    rawIp6Fcs[44] = static_cast<uint8_t>((1460u >> 8) & 0xffu);
    rawIp6Fcs[45] = static_cast<uint8_t>(1460u & 0xffu);
    rawIp6Fcs[40 + 1499] = 0x99u;
    AwdlDropCounters dfcs = {};
    uint32_t fLen = decapAwdlRaw80211ToEth(rawIp6Fcs, sizeof(rawIp6Fcs), outEth, sizeof(outEth), &dfcs);
    assert(fLen == 1514u && dfcs.dataRxFcsTrim == 1u && outEth[1513] == 0x99u);
}

void test_continuity_service_allowlist_and_priority() {
    auto prio = [](const char *s) -> int {
        return sheng_awdl_svc_priority(reinterpret_cast<const uint8_t *>(s), std::strlen(s) + 1u);
    };
    auto allowed = [](const char *s) -> int {
        return sheng_awdl_svc_allowed(reinterpret_cast<const uint8_t *>(s), std::strlen(s) + 1u);
    };
    // Tier 1 core AirDrop (incl. AirDropNW _asquic._udp) / AirPlay / Rapport pairing services
    assert(prio("_airdrop._tcp.local") == 1 && allowed("_airdrop._tcp.local") == 1);
    assert(prio("_asquic._udp.local") == 1 && allowed("_asquic._udp.local") == 1);
    assert(prio("_airplay._tcp.local") == 1 && allowed("_airplay._tcp.local") == 1);
    assert(prio("_raop._tcp.local") == 1 && allowed("_raop._tcp.local") == 1);
    assert(prio("_appsvcprepair._tcp.local") == 1);
    assert(prio("_applicationservicepairing._tcp.local") == 1);
    // Tier 2 Continuity services over AWDL
    assert(prio("_companion-link._tcp.local") == 2 && allowed("_companion-link._tcp.local") == 1);
    assert(prio("_rdlink._tcp.local") == 2 && allowed("_rdlink._tcp.local") == 1);
    assert(prio("_remotepairing._tcp.local") == 2 && allowed("_remotepairing._tcp.local") == 1);
    assert(prio("_sidecar._tcp.local") == 2 && allowed("_sidecar._tcp.local") == 1);
    assert(prio("_continuity._tcp.local") == 2 && allowed("_continuity._tcp.local") == 1);
    // Non-Continuity LAN noise (and generic _quic) stays blocked on AWDL MIF frames
    assert(prio("_quic._udp.local") == 0 && allowed("_quic._udp.local") == 0);
    assert(prio("_http._tcp.local") == 0 && allowed("_http._tcp.local") == 0);
    assert(prio("_smb._tcp.local") == 0 && allowed("_smb._tcp.local") == 0);
    assert(prio("_printer._tcp.local") == 0 && allowed("_printer._tcp.local") == 0);

    // Verify Tier 1 (_airdrop & D2D-coded _asquic._udp PTR/SRV/TXT) is emitted ahead of Tier 2
    // (_companion-link) even when Tier 2 is queued first, with valid AWDL air compression & <= 1536B budget.
    struct sheng_awdl_ioctl_state st = {};
    auto push_raw_rr = [&](uint8_t rr, const char *name_wire, size_t nlen, const uint8_t *val_wire, size_t vlen) {
        // Exact IOCTL 120 0x02 TLV wire format parsed by sheng_awdl_svc_parse:
        // [type=0x02][tlv_len u16le][kl=nlen+2 u16le][name[nlen]][rr][0x01][vl u16le][frag=0 u16le][val[vl]]
        uint8_t rec[192] = {};
        const size_t kl = nlen + 2u;
        const size_t body = 2u + kl + 4u + vlen;
        assert(3u + body <= sizeof(rec));
        rec[0] = 0x02u;
        rec[1] = static_cast<uint8_t>(body & 0xffu);
        rec[2] = static_cast<uint8_t>(body >> 8);
        rec[3] = static_cast<uint8_t>(kl & 0xffu);
        rec[4] = static_cast<uint8_t>(kl >> 8);
        std::memcpy(rec + 5u, name_wire, nlen);
        rec[5u + nlen] = rr;
        rec[6u + nlen] = 0x01u;
        rec[7u + nlen] = static_cast<uint8_t>(vlen & 0xffu);
        rec[8u + nlen] = static_cast<uint8_t>(vlen >> 8);
        rec[9u + nlen] = 0u;
        rec[10u + nlen] = 0u;
        std::memcpy(rec + 11u + nlen, val_wire, vlen);
        sheng_awdl_service_tlvs_apply(&st, rec, 3u + body, 0);
    };
    auto push_raw_ptr = [&](const char *name_wire, size_t nlen, const char *val_wire, size_t vlen) {
        push_raw_rr(SHENG_AWDL_RR_PTR, name_wire, nlen, reinterpret_cast<const uint8_t *>(val_wire), vlen);
    };
    const char kCompName[] = "\x0f_companion-link\x04_tcp\x05local\x00";
    const char kCompVal[]  = "\x03opd\x0f_companion-link\x04_tcp\x05local\x00";
    const char kDropName[] = "\x08_airdrop\x04_tcp\x05local\x00";
    const char kDropVal[]  = "\x03opd\x08_airdrop\x04_tcp\x05local\x00";
    const char kHttpName[] = "\x05_http\x04_tcp\x05local\x00";
    const char kHttpVal[]  = "\x03opd\x05_http\x04_tcp\x05local\x00";
    // Real D2D-compressed _asquic._udp.local (0xc0 0x1c = _udp.local, 0xc0 0x11 = local)
    const char kAsquicPtrName[] = "\x07_asquic\xc0\x1c\x00";
    const char kAsquicPtrVal[]  = "\x04" "100d\x07_asquic\xc0\x1c\x00";
    const char kAsquicInstName[] = "\x04" "100d\x07_asquic\xc0\x1c\x00";
    // SRV rdata: priority=0, weight=0, port=59767 (0xe977 BE), target=\x03opd\xc0\x11\x00
    const uint8_t kAsquicSrvVal[] = { 0x00u, 0x00u, 0x00u, 0x00u, 0xe9u, 0x77u, 0x03u, 'o', 'p', 'd', 0xc0u, 0x11u, 0x00u };
    const uint8_t kAsquicTxtVal[] = { 0x00u };
    push_raw_ptr(kCompName, sizeof(kCompName) - 1u, kCompVal, sizeof(kCompVal) - 1u);
    push_raw_ptr(kHttpName, sizeof(kHttpName) - 1u, kHttpVal, sizeof(kHttpVal) - 1u);
    push_raw_ptr(kDropName, sizeof(kDropName) - 1u, kDropVal, sizeof(kDropVal) - 1u);
    push_raw_ptr(kAsquicPtrName, sizeof(kAsquicPtrName) - 1u, kAsquicPtrVal, sizeof(kAsquicPtrVal) - 1u);
    push_raw_rr(SHENG_AWDL_RR_SRV, kAsquicInstName, sizeof(kAsquicInstName) - 1u, kAsquicSrvVal, sizeof(kAsquicSrvVal));
    push_raw_rr(SHENG_AWDL_RR_TXT, kAsquicInstName, sizeof(kAsquicInstName) - 1u, kAsquicTxtVal, sizeof(kAsquicTxtVal));

    struct Capture {
        uint8_t buf[sizeof(st.service_tlvs_scratch)];
        size_t len;
    } cap = {};
    struct sheng_awdl_ops ops = {};
    ops.ctx = &cap;
    ops.set_service_tlvs = [](void *c, const uint8_t *d, size_t n) -> int {
        auto *out = static_cast<Capture *>(c);
        if (d && n <= sizeof(out->buf)) {
            std::memcpy(out->buf, d, n);
            out->len = n;
        }
        return 0;
    };
    sheng_awdl_push_service_tlvs(&st, &ops);
    assert(cap.len > 0u && cap.len <= 1536u);
    // Verify emitted buffer ends on an exact whole-TLV boundary
    size_t walk = 0u;
    while (walk + 3u <= cap.len) {
        uint16_t tl = static_cast<uint16_t>(cap.buf[walk + 1u] | (static_cast<uint16_t>(cap.buf[walk + 2u]) << 8));
        assert(walk + 3u + tl <= cap.len);
        walk += 3u + tl;
    }
    assert(walk == cap.len);
    auto find_bytes = [&](const uint8_t *needle, size_t nlen) -> size_t {
        for (size_t i = 0u; i + nlen <= cap.len; ++i) {
            if (std::memcmp(cap.buf + i, needle, nlen) == 0) return i;
        }
        return static_cast<size_t>(-1);
    };
    // _airdrop._tcp.local -> 0xc0 0x07; _asquic._udp.local -> \x07_asquic\xc0\x0b; SRV target -> \x03opd\xc0\x0c
    const uint8_t kAirdropCompressed[2] = { 0xc0u, 0x07u };
    const uint8_t kAsquicCompressed[]   = { 0x07u, '_', 'a', 's', 'q', 'u', 'i', 'c', 0xc0u, 0x0bu };
    const uint8_t kAsquicSrvTarget[]    = { 0xe9u, 0x77u, 0x03u, 'o', 'p', 'd', 0xc0u, 0x0cu };
    const size_t pos_drop   = find_bytes(kAirdropCompressed, 2u);
    const size_t pos_asquic = find_bytes(kAsquicCompressed, sizeof(kAsquicCompressed));
    const size_t pos_srv    = find_bytes(kAsquicSrvTarget, sizeof(kAsquicSrvTarget));
    const size_t pos_comp   = find_bytes(reinterpret_cast<const uint8_t *>("companion-link"), 14u);
    const size_t pos_http   = find_bytes(reinterpret_cast<const uint8_t *>("_http"), 5u);
    assert(pos_drop != static_cast<size_t>(-1));
    assert(pos_asquic != static_cast<size_t>(-1));
    assert(pos_srv != static_cast<size_t>(-1));
    assert(pos_comp != static_cast<size_t>(-1));
    assert(pos_http == static_cast<size_t>(-1));
    assert(pos_drop < pos_comp);   // Tier 1 AirDrop strictly precedes Tier 2 companion-link
    assert(pos_asquic < pos_comp); // Tier 1 AirDropNW _asquic strictly precedes Tier 2 companion-link
}

void test_single_mac_mcc_vht80_guard() {
    // 1. 5 GHz 80 MHz block mapping
    assert(awdlVht80CenterMhz(5745u) == 5775u); // ch 149
    assert(awdlVht80CenterMhz(5785u) == 5775u); // ch 157 (same 80 MHz block!)
    assert(awdlVht80CenterMhz(5220u) == 5210u); // ch 44
    assert(awdlVht80CenterMhz(2437u) == 0u);    // 2.4 GHz ch 6

    // 2. Exact OPD2515 crash reproduction: en0 on ch 157 (5785 MHz) vs awdl0 on ch 149 (5745 MHz)
    //    and other different primary channels inside the same 80 MHz block (ch 153/161; US ch 36 vs 44)
    assert(awdlHasOverlapping80MhzBlock(5745u, true, 5785u));
    assert(!awdlShouldUseVht80(5745u, true, 5785u));
    assert(!awdlShouldUseVht80(5745u, true, 5765u));
    assert(!awdlShouldUseVht80(5745u, true, 5805u));
    assert(!awdlShouldUseVht80(5220u, true, 5180u));
    assert(awdlNeedsBwReconcile(true, true, true, 5745u, true, 5785u));
    assert(!awdlNeedsBwReconcile(true, true, false, 5745u, true, 5785u));

    // 3. Same primary channel (SCC): VHT80 permitted, no overlap conflict, no reconcile needed
    assert(!awdlHasOverlapping80MhzBlock(5745u, true, 5745u));
    assert(awdlShouldUseVht80(5745u, true, 5745u));
    assert(!awdlNeedsBwReconcile(true, true, true, 5745u, true, 5745u));

    // 4. Disconnected STA: VHT80 permitted for full AirDrop speed
    assert(!awdlHasOverlapping80MhzBlock(5745u, false, 0u));
    assert(awdlShouldUseVht80(5745u, false, 0u));
    assert(!awdlNeedsBwReconcile(true, true, true, 5745u, false, 0u));

    // 5. Cross-band / non-overlapping 5 GHz block: preserve VHT80 AirDrop throughput (only cap overlapping 80 MHz blocks)
    assert(!awdlHasOverlapping80MhzBlock(5745u, true, 5220u));
    assert(awdlShouldUseVht80(5745u, true, 5220u));
    assert(awdlShouldUseVht80(5745u, true, 2437u));
    assert(!awdlNeedsBwReconcile(true, true, true, 5745u, true, 5220u));
    assert(!awdlNeedsBwReconcile(true, true, true, 5745u, true, 2437u));

    // 6. Disabled/down AWDL vdev never asks for reconcile
    assert(!awdlNeedsBwReconcile(false, true, true, 5745u, true, 5785u));
    assert(!awdlNeedsBwReconcile(true, false, true, 5745u, true, 5785u));
}

void test_per_peer_cross_cluster_sync_phase() {
    const uint8_t selfMac[6]  = { 0xc2, 0xef, 0x10, 0xba, 0xd4, 0x80 };
    const uint8_t peerAMac[6] = { 0x7a, 0x28, 0x4c, 0x25, 0x89, 0xc8 }; // topMaster (cluster A, m=539)
    const uint8_t peerBMac[6] = { 0x86, 0xc6, 0x30, 0xbc, 0x97, 0x1f }; // target Mac mini (cluster B, topM=511)

    uint8_t seqA[16] = { 60, 60, 149, 60, 60, 60, 60, 60, 60, 60, 149, 60, 60, 60, 60, 60 };
    uint8_t seqB[16] = { 60, 60, 149, 60, 60, 60, 60, 60, 60, 60, 149, 60, 60, 60, 60, 60 };

    auto makeMif = [](const uint8_t src[6], const uint8_t top[6], uint32_t topMetric,
                      uint16_t nextAwSeq, uint16_t txDownTu, const uint8_t seq[16],
                      uint32_t phyTxUs, uint8_t *out, uint32_t cap) -> uint32_t {
        AwdlBuildActionParams p = {};
        p.subtype = kAwdlSubtypeMif;
        p.srcMac = src;
        p.masterChan = 149u;
        p.nextAwChan = 149u;
        p.phyTxTimeUs = phyTxUs;
        p.targetTxTimeUs = phyTxUs;
        p.nextAwSeq = nextAwSeq;
        p.txDownCounter = txDownTu;
        p.remainingAwLen = 16u;
        memcpy(p.chanSeq, seq, 16u);
        memcpy(p.topMaster, top, 6u);
        memcpy(p.syncAddr, top, 6u);
        p.topMasterMetric = topMetric;
        p.selfMetric = topMetric;
        p.distToMaster = 0u;
        return buildAwdlActionFrame80211(out, cap, p);
    };

    // 1. Divergent AWDL clusters: peerA is elected topMaster (slot 0 at t0), while peerB is in a
    //    separate cluster shifted by +2 slots (slot 2 = ch149 at t0, slot 4 = ch60 at t0 + 2 EAW).
    AwdlEngineState st;
    st.init(selfMac, "CN", 60u);
    uint8_t frmA[1024] = {}, frmB[1024] = {};
    const uint64_t t0 = 1000000ULL;
    const uint64_t kEawUs = 64ULL * 1024ULL; // 65536 us
    uint32_t lenA = makeMif(peerAMac, peerAMac, 539u, 1u, 64u, seqA, 0x10000000u, frmA, sizeof(frmA));
    uint32_t lenB = makeMif(peerBMac, peerBMac, 511u, 9u, 64u, seqB, 0x20000000u, frmB, sizeof(frmB));
    assert(lenA > kAwdl80211MgmtHdr && lenB > kAwdl80211MgmtHdr);

    assert(st.onRxActionBody(frmA + kAwdl80211MgmtHdr, lenA - kAwdl80211MgmtHdr,
                             peerAMac, kAwdlBssid, -55, 5745u, t0, 1000u) != nullptr);
    assert(st.onRxActionBody(frmB + kAwdl80211MgmtHdr, lenB - kAwdl80211MgmtHdr,
                             peerBMac, kAwdlBssid, -37, 5745u, t0, 1001u) != nullptr);
    assert(!st.isMaster && memcmp(st.topMaster, peerAMac, 6u) == 0 && st.hasMasterSyncPhase);

    // At t0 + 10000us: global topMaster (peerA) is in slot 0 (ch60), while peerB is in slot 2 (ch149)!
    // Must use peerB's OWN AW phase -> ON ch149!
    assert(st.isPeerOnChanNow(peerBMac, t0 + 10000ULL, 149u));
    // Guard band: txDownTu = 2 (<= 3) at end of peerB's single-slot ch149 window (next slot 3 is ch60) -> defer!
    assert(!st.isPeerOnChanNow(peerBMac, t0 + 62ULL * 1024ULL, 149u));
    // At t0 + 2*EAW + 10000us: global topMaster (peerA) is in slot 2 (ch149), while peerB is in slot 4 (ch60)!
    // Must use peerB's OWN AW phase -> OFF ch149 (defer, preventing r2 off-channel blast)!
    assert(!st.isPeerOnChanNow(peerBMac, t0 + 2ULL * kEawUs + 10000ULL, 149u));
    // Same-cluster peerA still tracks its own slot 0 (ch60) -> false, slot 2 (ch149) -> true.
    assert(!st.isPeerOnChanNow(peerAMac, t0 + 10000ULL, 149u));
    assert(st.isPeerOnChanNow(peerAMac, t0 + 2ULL * kEawUs + 10000ULL, 149u));

    // 2. Even when hasMasterSyncPhase == false (e.g., Pad is master with metric 600), per-peer sync
    //    still accurately gates peerB on its own AW schedule!
    AwdlEngineState stMaster;
    stMaster.init(selfMac, "CN", 600u);
    assert(stMaster.onRxActionBody(frmB + kAwdl80211MgmtHdr, lenB - kAwdl80211MgmtHdr,
                                   peerBMac, kAwdlBssid, -37, 5745u, t0, 1000u) != nullptr);
    assert(stMaster.isMaster && !stMaster.hasMasterSyncPhase);
    assert(stMaster.isPeerOnChanNow(peerBMac, t0 + 10000ULL, 149u));
    assert(!stMaster.isPeerOnChanNow(peerBMac, t0 + kEawUs + 10000ULL, 149u));

    // 3. Fallback: if a peer was ingested with rxTsfUs == 0 (hasChanSeq && !hasSyncPhase),
    //    fall back to global hasMasterSyncPhase.
    const uint8_t peerCMac[6] = { 0x62, 0xaa, 0x7d, 0xee, 0x47, 0xa9 };
    uint8_t frmC[1024] = {};
    uint32_t lenC = makeMif(peerCMac, peerAMac, 539u, 9u, 64u, seqB, 0x30000000u, frmC, sizeof(frmC));
    assert(st.onRxActionBody(frmC + kAwdl80211MgmtHdr, lenC - kAwdl80211MgmtHdr,
                             peerCMac, kAwdlBssid, -40, 5745u, 0ULL, 1002u) != nullptr);
    assert(!st.isPeerOnChanNow(peerCMac, t0 + 10000ULL, 149u));                  // master slot 0 = ch60
    assert(st.isPeerOnChanNow(peerCMac, t0 + 2ULL * kEawUs + 10000ULL, 149u));   // master slot 2 = ch149

    // 4. Underflow-safe anchor: rxTsfUs (10000us) < intoCycleTu * 1024 (44 * 1024 = 45056us).
    AwdlEngineState stSmallTsf;
    stSmallTsf.init(selfMac, "CN", 600u);
    uint8_t frmSmall[1024] = {};
    uint32_t lenSmall = makeMif(peerBMac, peerBMac, 511u, 11u, 20u, seqB, 0x1000u, frmSmall, sizeof(frmSmall));
    assert(stSmallTsf.onRxActionBody(frmSmall + kAwdl80211MgmtHdr, lenSmall - kAwdl80211MgmtHdr,
                                     peerBMac, kAwdlBssid, -37, 5745u, 10000ULL, 1000u) != nullptr);
    // At t=10000us: txDown=20 > 3, slot = (11 >> 2) & 0xf = 2 (ch149) -> ON ch149
    assert(stSmallTsf.isPeerOnChanNow(peerBMac, 10000ULL, 149u));
    // At t=10000 + 18*1024: txDown=2 <= 3, next slot 3 is ch60 -> guard band defer!
    assert(!stSmallTsf.isPeerOnChanNow(peerBMac, 10000ULL + 18ULL * 1024ULL, 149u));
    // At t=10000 + 25*1024: slot 3 (ch60) -> OFF ch149!
    assert(!stSmallTsf.isPeerOnChanNow(peerBMac, 10000ULL + 25ULL * 1024ULL, 149u));
}

void test_sparse_cold_peer_wake_and_non_sticky_recovery() {
    const uint8_t selfMac[6]   = { 0xc2, 0xef, 0x10, 0xba, 0xd4, 0x80 };
    const uint8_t iphoneMac[6] = { 0x62, 0xaa, 0x7d, 0xee, 0x47, 0xa9 }; // idle sparse iPhone (2/16 on ch149)
    const uint8_t macMac[6]    = { 0xae, 0x5e, 0xe0, 0x3a, 0x4d, 0x25 }; // dense active Mac mini (11/16 on ch149)

    uint8_t sparseSeq[16] = { 56, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0 };
    uint8_t denseSeq[16]  = {};
    fillCountryChanSeq("CN", denseSeq, nullptr, nullptr); // 11/16 on ch149

    auto makeMif = [](const uint8_t src[6], uint16_t nextAwSeq, uint16_t txDownTu,
                      const uint8_t seq[16], uint8_t *out, uint32_t cap) -> uint32_t {
        AwdlBuildActionParams p = {};
        p.subtype = kAwdlSubtypeMif;
        p.srcMac = src;
        p.masterChan = 149u;
        p.nextAwChan = 149u;
        p.phyTxTimeUs = 0x10000000u;
        p.targetTxTimeUs = 0x10000000u;
        p.nextAwSeq = nextAwSeq;
        p.txDownCounter = txDownTu;
        p.remainingAwLen = 16u;
        memcpy(p.chanSeq, seq, 16u);
        memcpy(p.topMaster, src, 6u);
        memcpy(p.syncAddr, src, 6u);
        p.topMasterMetric = 512u;
        p.selfMetric = 512u;
        p.distToMaster = 0u;
        return buildAwdlActionFrame80211(out, cap, p);
    };

    AwdlEngineState st;
    st.init(selfMac, "CN", 60u);
    uint8_t frmIph[1024] = {}, frmMac[1024] = {};
    const uint64_t t0 = 2000000ULL;
    // Slot 2 = ch149 at t0 (nextAwSeq=9, txDownTu=64 => start of slot 2!)
    uint32_t lenIph = makeMif(iphoneMac, 9u, 64u, sparseSeq, frmIph, sizeof(frmIph));
    uint32_t lenMac = makeMif(macMac,    9u, 64u, denseSeq,  frmMac, sizeof(frmMac));
    assert(lenIph > kAwdl80211MgmtHdr && lenMac > kAwdl80211MgmtHdr);
    assert(st.onRxActionBody(frmIph + kAwdl80211MgmtHdr, lenIph - kAwdl80211MgmtHdr,
                             iphoneMac, kAwdlBssid, -32, 5745u, t0, 10000u) != nullptr);
    assert(st.onRxActionBody(frmMac + kAwdl80211MgmtHdr, lenMac - kAwdl80211MgmtHdr,
                             macMac, kAwdlBssid, -30, 5745u, t0, 10000u) != nullptr);

    // 1. Slot counting & schedule-density classification (Finding 4B v2):
    //    Sparse peer (1..3/16 slots on ch149, e.g. idle iPhone or Mac mini seq=56,149,6,149) MUST
    //    stay on 0x7009 wake path across multi-packet handshakes (TCP SYN -> SYN-ACK -> ACK, ping6,
    //    AirDrop PIN) even after unicast RX — premature flip to TCL on 1 RX/ACK kills TCP handshakes
    //    with 100% r2 under cross-channel MCC. Dense peer (>= 4/16 slots) ALWAYS uses TCL Bank 1 RAW.
    assert(st.countPeerChanSlots(iphoneMac, 149u) == 2u);
    assert(st.countPeerChanSlots(macMac, 149u) == 11u);
    assert(st.isPeerSparseOnChan(iphoneMac, 149u));
    assert(!st.isPeerSparseOnChan(macMac, 149u));
    assert(!st.isPeerSparseOnChan(iphoneMac, 44u)); // 0 slots on ch44 -> false (not sparse on ch44)

    // 2. Unicast RX does NOT prematurely kick a still-sparse peer onto TCL, while arming the
    //    < 20ms same-AW immediate-reply fast-path (isPeerRecentlyRx).
    assert(!st.isPeerRecentlyRx(iphoneMac, 10200u));
    st.notePeerUnicastRx(iphoneMac, 10200u);
    assert(st.isPeerSparseOnChan(iphoneMac, 149u));       // still 2/16 sparse -> stays on awdlWakeQ
    assert(st.isPeerRecentlyRx(iphoneMac, 10200u));       // 0ms delta -> immediate same-AW reply
    assert(st.isPeerRecentlyRx(iphoneMac, 10219u));       // 19ms < 20ms -> immediate same-AW reply
    assert(!st.isPeerRecentlyRx(iphoneMac, 10220u));      // >= 20ms -> back to coldAwOnly alignment
    assert(!st.isPeerRecentlyRx(iphoneMac, 10199u));      // underflow guard (nowMs < lastUnicastRxMs)

    // 3. Automatic promotion to full-speed TCL the instant the peer upgrades ChanSeq to dense (>= 4/16)
    //    and automatic fallback to awdlWakeQ when the peer returns to idle sparse (<= 3/16).
    uint8_t frmIphDense[1024] = {};
    uint32_t lenIphDense = makeMif(iphoneMac, 9u, 64u, denseSeq, frmIphDense, sizeof(frmIphDense));
    assert(st.onRxActionBody(frmIphDense + kAwdl80211MgmtHdr, lenIphDense - kAwdl80211MgmtHdr,
                             iphoneMac, kAwdlBssid, -30, 5745u, t0 + 100000ULL, 10500u) != nullptr);
    assert(st.countPeerChanSlots(iphoneMac, 149u) == 11u);
    assert(!st.isPeerSparseOnChan(iphoneMac, 149u));      // promoted to TCL VHT80 immediately!
    // Return to idle sparse -> automatically back to awdlWakeQ
    assert(st.onRxActionBody(frmIph + kAwdl80211MgmtHdr, lenIph - kAwdl80211MgmtHdr,
                             iphoneMac, kAwdlBssid, -32, 5745u, t0 + 200000ULL, 20000u) != nullptr);
    assert(st.countPeerChanSlots(iphoneMac, 149u) == 2u);
    assert(st.isPeerSparseOnChan(iphoneMac, 149u));

    // 4. coldAwOnly window narrowing in isPeerOnChanNow():
    //    Slot 2 is ch149 (eawTu = 64 TU). Opening 24 TU = txDownTu in [40..64].
    //    At t0 + 4 TU: txDownTu = 60 -> inside opening 24 TU AW -> both hot & coldAwOnly true
    assert(st.isPeerOnChanNow(iphoneMac, t0 + 200000ULL + 4ULL * 1024ULL, 149u, false));
    assert(st.isPeerOnChanNow(iphoneMac, t0 + 200000ULL + 4ULL * 1024ULL, 149u, true));
    //    At t0 + 24 TU: txDownTu = 40 -> boundary -> still true
    assert(st.isPeerOnChanNow(iphoneMac, t0 + 200000ULL + 24ULL * 1024ULL, 149u, true));
    //    At t0 + 200000 + 25 TU: txDownTu = 39 -> past opening 24 TU AW -> hot TCL still true, coldAwOnly FALSE!
    assert(st.isPeerOnChanNow(iphoneMac, t0 + 200000ULL + 25ULL * 1024ULL, 149u, false));
    assert(!st.isPeerOnChanNow(iphoneMac, t0 + 200000ULL + 25ULL * 1024ULL, 149u, true));
    //    Off-channel slot 3 (t0 + 200000 + 68 TU): both false
    assert(!st.isPeerOnChanNow(iphoneMac, t0 + 200000ULL + 68ULL * 1024ULL, 149u, false));
    assert(!st.isPeerOnChanNow(iphoneMac, t0 + 200000ULL + 68ULL * 1024ULL, 149u, true));
}

} // namespace

static void test_finding5a_slot_guard_and_rc_reset_policy() {
    // 1. P2 Slot-End Guard (8 TU before away slot, 0 trigger on consecutive curChan / SCC)
    const uint8_t selfMac[6] = { 0xc2, 0xef, 0x10, 0xba, 0xd4, 0x80 };
    const uint8_t peerMac[6] = { 0xae, 0x5e, 0xe0, 0x3a, 0x4d, 0x25 };
    const uint8_t sccMac[6]  = { 0x62, 0xaa, 0x7d, 0xee, 0x47, 0xa9 };

    AwdlEngineState st;
    st.init(selfMac, "US", 60u);
    const uint64_t t0 = 500000000ULL;

    // Dense cross-channel peer: slots 0..7 = ch149, slots 8..11 = ch6, slots 12..15 = ch149
    // Slot 7 (nextAwSeq=28, txDownTu=64 -> awSeq 28..31 = slot 7) -> Slot 8 hops away from ch149 to ch6.
    const uint8_t denseHopSeq[16] = { 149,149,149,149, 149,149,149,149, 6,6,6,6, 149,149,149,149 };
    auto makeMif5a = [](const uint8_t src[6], uint32_t metric, uint16_t nextAwSeq,
                        const uint8_t seq[16], uint8_t *out, uint32_t cap) -> uint32_t {
        AwdlBuildActionParams p = {};
        p.subtype = kAwdlSubtypeMif;
        p.srcMac = src;
        p.masterChan = 149u;
        p.nextAwChan = 149u;
        p.phyTxTimeUs = 0x10000000u;
        p.targetTxTimeUs = 0x10000000u;
        p.nextAwSeq = nextAwSeq;
        p.txDownCounter = 64u;
        p.remainingAwLen = 16u;
        memcpy(p.chanSeq, seq, 16u);
        memcpy(p.topMaster, src, 6u);
        memcpy(p.syncAddr, src, 6u);
        p.topMasterMetric = metric;
        p.selfMetric = metric;
        p.distToMaster = 0u;
        return buildAwdlActionFrame80211(out, cap, p);
    };
    uint8_t frm[1024] = {};
    uint32_t flen = makeMif5a(peerMac, 510u, 28u, denseHopSeq, frm, sizeof(frm));
    assert(flen > kAwdl80211MgmtHdr);
    assert(st.onRxActionBody(frm + kAwdl80211MgmtHdr, flen - kAwdl80211MgmtHdr,
                             peerMac, kAwdlBssid, -35, 5745u, t0, 1000u) != nullptr);

    // At t0 + 55 TU -> txDownTu = 9 TU (> 8 TU guard): still allowed to TX on ch149.
    assert(st.isPeerOnChanNow(peerMac, t0 + 55ULL * 1024ULL, 149u) == true);
    // At t0 + 56 TU -> txDownTu = 8 TU (<= 8 TU guard, next slot 8 = ch6): MUST defer! (Fail-before-Fix on 3 TU)
    assert(st.isPeerOnChanNow(peerMac, t0 + 56ULL * 1024ULL, 149u) == false);
    // At t0 + 59 TU -> txDownTu = 5 TU (<= 8 TU guard): MUST defer!
    assert(st.isPeerOnChanNow(peerMac, t0 + 59ULL * 1024ULL, 149u) == false);

    // Consecutive ch149 / SCC peer (all 16 slots = 149): zero guard trigger even at txDownTu = 1 TU!
    const uint8_t all149Seq[16] = { 149,149,149,149, 149,149,149,149, 149,149,149,149, 149,149,149,149 };
    flen = makeMif5a(sccMac, 500u, 28u, all149Seq, frm, sizeof(frm));
    assert(flen > kAwdl80211MgmtHdr);
    assert(st.onRxActionBody(frm + kAwdl80211MgmtHdr, flen - kAwdl80211MgmtHdr,
                             sccMac, kAwdlBssid, -35, 5745u, t0, 1000u) != nullptr);
    assert(st.isPeerOnChanNow(sccMac, t0 + 63ULL * 1024ULL, 149u) == true);

    // 2. 5A-Guard pure policy: awdlShouldResetPeerRateCtrl() boundary matrix
    // Nominal absorbing-state deadlock: 8 consecutive r2 over 300ms (first=10000, last=10300, now=10300), peer alive 500ms ago, dense, no prior reset -> TRUE
    assert(awdlShouldResetPeerRateCtrl(8u, 10000u, 10300u, 10300u, true, 9800u, false, 0u) == true);
    // Below min consec (7 < 8) -> FALSE
    assert(awdlShouldResetPeerRateCtrl(7u, 10000u, 10300u, 10300u, true, 9800u, false, 0u) == false);
    // Single 65ms ch6 burst (lastR2Ms - firstR2Ms = 249ms < 250ms) -> FALSE
    assert(awdlShouldResetPeerRateCtrl(16u, 10000u, 10249u, 10249u, true, 9800u, false, 0u) == false);
    // Review #1: short burst that STOPPED (first=10000, last=10045 -> 45ms span) and sat idle until now=10400 -> MUST stay FALSE!
    assert(awdlShouldResetPeerRateCtrl(16u, 10000u, 10045u, 10400u, true, 10300u, false, 0u) == false);
    // Exact 250ms span -> TRUE
    assert(awdlShouldResetPeerRateCtrl(8u, 10000u, 10250u, 10250u, true, 9800u, false, 0u) == true);
    // Stale historical streak (> 5000ms since lastR2Ms) -> FALSE
    assert(awdlShouldResetPeerRateCtrl(8u, 10000u, 10300u, 15301u, true, 15200u, false, 0u) == false);
    // Unsigned underflow (lastR2Ms < firstR2Ms or nowMs < lastR2Ms) -> FALSE
    assert(awdlShouldResetPeerRateCtrl(8u, 10500u, 10300u, 10300u, true, 9800u, false, 0u) == false);
    assert(awdlShouldResetPeerRateCtrl(8u, 10000u, 10300u, 10200u, true, 9800u, false, 0u) == false);
    // Departed / unreachable peer (!peerAlive or stale > 3000ms) -> FALSE
    assert(awdlShouldResetPeerRateCtrl(20u, 10000u, 10400u, 10400u, false, 10350u, false, 0u) == false);
    assert(awdlShouldResetPeerRateCtrl(20u, 10000u, 10400u, 10400u, true, 7399u, false, 0u) == false);
    assert(awdlShouldResetPeerRateCtrl(20u, 10000u, 10400u, 10400u, true, 7400u, false, 0u) == true);
    // Sparse peer (handled by Finding 4B awdlWakeQ 0x7009) -> FALSE
    assert(awdlShouldResetPeerRateCtrl(20u, 10000u, 10400u, 10400u, true, 10300u, true, 0u) == false);
    // Per-peer cooldown (< 2000ms -> FALSE; >= 2000ms -> TRUE)
    assert(awdlShouldResetPeerRateCtrl(20u, 10000u, 11999u, 11999u, true, 11900u, false, 10000u) == false);
    assert(awdlShouldResetPeerRateCtrl(20u, 10000u, 12000u, 12000u, true, 11900u, false, 10000u) == true);

    // 3. AwdlTclPeerFailTracker: latch-at-3rd-r2 idle-gap defense, TCP RTO gap survival, r0 clear, multi-peer non-starvation
    AwdlTclPeerFailTracker tr;
    tr.resetAll();
    const uint8_t peerA[6] = { 0xaa, 0x11, 0x22, 0x33, 0x44, 0x01 };
    const uint8_t peerB[6] = { 0xba, 0x11, 0x22, 0x33, 0x44, 0x02 };
    const uint8_t mcast[6] = { 0x33, 0x33, 0x00, 0x00, 0x00, 0xfb };

    // Multicast must be ignored
    for (uint32_t i = 0; i < 20u; ++i) tr.recordResult(mcast, false, 1000u + i * 30u);
    AwdlTclPeerFailCand cands[AwdlTclPeerFailTracker::kMaxTracked] = {};
    assert(tr.copyCandidates(2000u, cands, AwdlTclPeerFailTracker::kMaxTracked) == 0u);

    // Idle-gap bypass defense (Skeptic Note 4): 2 isolated r2 at t=1000..1010, idle 2s, then 10-frame 50ms ch6 burst at t=3000..3045 ->
    // firstR2Ms only latches at 3rd r2 (t=3000), so span at t=3060 is 60ms (< 250ms) -> 0 candidates!
    tr.recordResult(peerA, false, 1000u);
    tr.recordResult(peerA, false, 1010u);
    for (uint32_t i = 0; i < 10u; ++i) tr.recordResult(peerA, false, 3000u + i * 5u);
    assert(tr.copyCandidates(3060u, cands, AwdlTclPeerFailTracker::kMaxTracked) == 0u);
    // Review #1 (Fail-before-Fix): short 45ms burst that STOPS (no new r2) and sits idle for >= 250ms
    // MUST NOT false-trigger when nowMs advances to t=3400 (actual r2 span lastR2Ms-firstR2Ms is still 45ms < 250ms!).
    assert(tr.copyCandidates(3400u, cands, AwdlTclPeerFailTracker::kMaxTracked) == 0u);

    // Real TCP RTO backoff survival (1.5s gaps <= 5000ms): 8 r2 spaced 1500ms apart MUST trigger!
    tr.clearPeer(peerA);
    for (uint32_t i = 0; i < 8u; ++i) tr.recordResult(peerA, false, 10000u + i * 1500u);
    assert(tr.copyCandidates(21000u, cands, AwdlTclPeerFailTracker::kMaxTracked) == 1u);
    assert(cands[0].consecR2 == 8u && cands[0].firstR2Ms == 13000u); // latched at 3rd r2 (i=2)

    // r0 clears streak immediately
    tr.recordResult(peerA, true, 21100u);
    for (uint32_t i = 0; i < 7u; ++i) tr.recordResult(peerA, false, 24000u + i * 50u);
    assert(tr.copyCandidates(24400u, cands, AwdlTclPeerFailTracker::kMaxTracked) == 0u);

    // Multi-peer non-starvation (Skeptic Note 3): BOTH peerA (slot 0) and peerB (slot 1) hit >= 8 r2 over >= 250ms.
    // copyCandidates MUST return BOTH so a departed/cooldown peerA never starves live peerB!
    tr.recordResult(peerA, false, 24450u); // 8th r2 for peerA (firstR2Ms latched at i=2 = 24100u, span = 350ms)
    for (uint32_t i = 0; i < 8u; ++i) tr.recordResult(peerB, false, 24050u + i * 50u); // firstR2Ms = 24150u, span = 350ms
    uint32_t nCand = tr.copyCandidates(24500u, cands, AwdlTclPeerFailTracker::kMaxTracked);
    assert(nCand == 2u);
    assert(memcmp(cands[0].mac, peerA, 6u) == 0 && cands[0].consecR2 == 8u && cands[0].firstR2Ms == 24100u);
    assert(memcmp(cands[1].mac, peerB, 6u) == 0 && cands[1].consecR2 == 8u && cands[1].firstR2Ms == 24150u);

    // A timeout leaves A eligible after drain, without blocking B or repeatedly
    // waiting for the same frames. Eight more failures allow a fresh busy drain.
    const auto busyA = [](const uint8_t *mac) { return mac[5] == 1u; };
    auto retry = tr;
    assert(retry.copyCandidates(24500u, cands, 2u, busyA) == 2u);
    retry.noteDrainTimeout(cands[0]);
    assert(retry.copyCandidates(27500u, cands, 2u, busyA) == 1u && !memcmp(cands[0].mac, peerB, 6u));
    assert(retry.copyCandidates(27500u, cands, 2u) == 2u);
    assert(retry.copyCandidates(29450u, cands, 2u) == 1u);
    assert(retry.copyCandidates(29451u, cands, 2u) == 0u);
    for (unsigned i = 0; i < 8; ++i) {
        retry.recordResult(peerA, false, 29500u + 50u * i);
        assert(retry.copyCandidates(29500u + 50u * i, cands, 2u, busyA) == (i == 7u ? 1u : 0u));
    }
    retry.noteDrainTimeout(cands[0]);
    for (unsigned i = 0; i < 8; ++i) {
        retry.recordResult(peerA, false, 32000u + 50u * i);
        assert(retry.copyCandidates(32000u + 50u * i, cands, 2u, busyA) == (i == 7u ? 1u : 0u));
    }

    // Continuous completions and refills can leave a frame pending on every tick.
    // Stop replenishment only after selection. A success while draining cancels that reset.
    AwdlTclPeerFailTracker failures{};
    AwdlTclPeerFailCand selected{};
    for (unsigned i = 0; i < 208; ++i) {
        const uint64_t now = 1000u + 50u * i;
        failures.recordResult(peerA, false, now);
        assert(failures.copyCandidates(now, &selected, 1u) == (i >= 7u ? 1u : 0u));
    }
    failures.recordResult(peerA, false, 11400u);
    failures.recordResult(peerB, true, 11401u);
    assert(failures.sameStreak(selected));
    failures.recordResult(peerA, true, 11402u);
    assert(!failures.sameStreak(selected));
    for (unsigned i = 0; i < 8; ++i) failures.recordResult(peerA, false, 11403u + 50u * i);
    assert(!failures.sameStreak(selected));
    failures.noteDrainTimeout(selected); // the old timeout cannot suppress the new streak
    assert(failures.copyCandidates(11753u, &selected, 1u, busyA) == 1u);
    assert(failures.sameStreak(selected));

    tr.clearPeer(peerA);
    nCand = tr.copyCandidates(24510u, cands, AwdlTclPeerFailTracker::kMaxTracked);
    assert(nCand == 1u && memcmp(cands[0].mac, peerB, 6u) == 0 && cands[0].lastR2Ms == 24400u);

    // 4. Review #2: AwdlWakeQueueMeta strict FIFO across slot reuse + HoL-free isolation + pending-peer drain check
    AwdlWakeQueueMeta wq;
    wq.resetAll();
    assert(!wq.hasPendingForPeer(peerA));
    // Enqueue A (slot 0, seq=1), B (slot 1, seq=2) for same peerA -> pop A (slot 0) -> enqueue C (reuses slot 0, seq=3)
    int slotA = wq.pushSlot(peerA, 1000u);
    int slotB = wq.pushSlot(peerA, 1000u); // identical enqMs tie MUST still preserve strict FIFO via seq!
    assert(slotA == 0 && slotB == 1);
    assert(wq.hasPendingForPeer(peerA));
    assert(!wq.hasPendingForPeer(peerB));
    uint32_t expCnt = 0u;
    int pick1 = wq.pickOldestReady(1005u, 1200u, [&](const uint8_t *) { return true; }, &expCnt);
    assert(pick1 == slotA && expCnt == 0u);
    wq.release(static_cast<uint32_t>(pick1));
    // Now C reuses slot 0 while older B sits at slot 1
    int slotC = wq.pushSlot(peerA, 1010u);
    assert(slotC == 0);
    // MUST pick older B (slot 1, seq=2) BEFORE newer C (slot 0, seq=3)!
    int pick2 = wq.pickOldestReady(1015u, 1200u, [&](const uint8_t *) { return true; }, &expCnt);
    assert(pick2 == slotB);
    wq.release(static_cast<uint32_t>(pick2));
    // Still pending C for peerA (so sparse->dense transition must keep draining before TCL!)
    assert(wq.hasPendingForPeer(peerA));
    // HoL-free across peers: enqueue peerB (seq=4), mark peerA NOT ready -> peerB still dequeues immediately!
    int slotPeerB = wq.pushSlot(peerB, 1020u);
    int pickB = wq.pickOldestReady(1025u, 1200u, [&](const uint8_t dst[6]) { return memcmp(dst, peerB, 6u) == 0; }, &expCnt);
    assert(pickB == slotPeerB);
    wq.release(static_cast<uint32_t>(pickB));
    // Finally drain C -> peerA has no pending wake frames left
    int pick3 = wq.pickOldestReady(1030u, 1200u, [&](const uint8_t *) { return true; }, &expCnt);
    assert(pick3 == slotC);
    wq.release(static_cast<uint32_t>(pick3));
    assert(!wq.hasPendingForPeer(peerA));
    // TTL expiration (>= 1200ms)
    int slotStale = wq.pushSlot(peerA, 2000u);
    assert(slotStale >= 0);
    assert(wq.pickOldestReady(3200u, 1200u, [&](const uint8_t *) { return false; }, &expCnt) == -1);
    assert(expCnt == 1u && !wq.hasPendingForPeer(peerA));
}

static void testAwdlPeerRetry() {
    // SET 415 can precede the first listing. One transient failure must
    // yield to the next address without giving up its own queue slot.
    AwdlPeerRequest q[2] = {{true, {2,0,0,0,0,9}}, {true, {2,0,0,0,0,10}}};
    q[0].kind = AwdlPeerRequest::Posted;
    AwdlPeerRequest attempt{};
    assert(beginAwdlPeerRequest(q, false, 0, attempt));
    assert(awdlPeerRequestsFull(q) && attempt.mac[5] == 9);
    assert(!finishAwdlPeerRequest(q, attempt, true));
    assert(!beginAwdlPeerRequest(q, true, 0, attempt));
    assert(beginAwdlPeerRequest(q, false, 0, attempt) && attempt.mac[5] == 10);
    assert(attempt.kind == AwdlPeerRequest::Traffic);
    assert(beginAwdlPeerRequest(q, false, 0, attempt) && attempt.mac[5] == 9);
    assert(attempt.kind == AwdlPeerRequest::Retry);
    assert(finishAwdlPeerRequest(q, attempt, true)); // no third attempt
    assert(!q[0].used);

    sheng_awdl_nodes nodes{};
    postAwdlNode(nodes, attempt.mac, true);
    assert(sheng_awdl_nodes_claim(&nodes, attempt.mac));
    assert(sheng_awdl_nodes_finish_hw(&nodes, attempt.mac, OPD_AWDL_PEER_CURRENT));
    postAwdlNode(nodes, attempt.mac, false);
    assert(!sheng_awdl_nodes_finish_hw(&nodes, attempt.mac, OPD_AWDL_PEER_CURRENT));

    q[0] = {true, {2,0,0,0,0,9}, AwdlPeerRequest::Posted};
    assert(beginAwdlPeerRequest(q, false, 0, attempt));
    assert(cancelAwdlPeerRequest(q, attempt.mac));
    q[0] = {true, {2,0,0,0,0,9}, AwdlPeerRequest::Posted};
    assert(!finishAwdlPeerRequest(q, attempt, true)); // cancellation followed by new 415
    assert(q[0].kind == AwdlPeerRequest::Posted && !q[1].used);

    assert(beginAwdlPeerRequest(q, false, 40, attempt));
    attempt.waitForTx(40);
    assert(!finishAwdlPeerRequest(q, attempt, true));
    q[1] = {true, {2,0,0,0,0,10}};
    assert(beginAwdlPeerRequest(q, false, 41, attempt) && attempt.mac[5] == 10);
    assert(!beginAwdlPeerRequest(q, false, 79, attempt));
    assert(beginAwdlPeerRequest(q, false, 80, attempt) && attempt.mac[5] == 9);
    attempt.waitForTx(80);
    assert(attempt.txDeadline == 20040 && attempt.checkTxAt == 120);
    assert(!finishAwdlPeerRequest(q, attempt, true));
    assert(beginAwdlPeerRequest(q, false, 20040, attempt));
    assert(finishAwdlPeerRequest(q, attempt, false) && !q[0].used);
}

static void testAwdlPendingPeers() {
    const auto takeAwdlPeerRequest = [](auto &q, bool busy, uint8_t *mac) {
        AwdlPeerRequest request{};
        if (!beginAwdlPeerRequest(q, busy, 0, request)) return false;
        memcpy(mac, request.mac, 6);
        return request.kind == AwdlPeerRequest::Traffic;
    };
    // RX, TX and SET 415 can address the entire software peer list.
    // A full hardware table must not limit how many requests can wait.
    AwdlPeerRequests roster{};
    uint8_t addr[6] = {2};
    for (unsigned i = 1; i <= OPD_AWDL_MAX_PEERS; ++i) {
        addr[5] = static_cast<uint8_t>(i);
        auto *q = awdlPeerRequestSlot(roster, addr);
        assert(q && !q->used);
        memcpy(q->mac, addr, 6u);
        q->used = true;
    }
    assert(awdlPeerRequestsFull(roster));
    addr[5] = 99;
    assert(!awdlPeerRequestSlot(roster, addr));
    for (unsigned i = 1; i <= OPD_AWDL_MAX_PEERS; ++i) {
        addr[5] = OPD_AWDL_MAX_PEERS;
        auto *queued = awdlPeerRequestSlot(roster, addr);
        assert(queued && queued->used);
        assert(!takeAwdlPeerRequest(roster, true, addr));
        assert(takeAwdlPeerRequest(roster, false, addr) && addr[5] == i);
    }
    assert(!takeAwdlPeerRequest(roster, false, addr));

    // Stress the same operations with a short queue to force overflow.
    AwdlPeerRequest pending[4] = {
        {true, {2,0,0,0,0,1}}, {true, {2,0,0,0,0,2}},
        {true, {2,0,0,0,0,3}}, {true, {2,0,0,0,0,4}},
    };
    // An earlier CREATE timed out. Keep all four requests until the
    // worker resolves the late response, except a peer that aged out.
    uint8_t mac[6] = {};
    for (unsigned i = 0; i < 5; ++i)
        assert(!takeAwdlPeerRequest(pending, true, mac));
    const uint8_t expired[6] = {2,0,0,0,0,2};
    const uint8_t fifth[6] = {2,0,0,0,0,5};
    assert(awdlPeerRequestsFull(pending) && !awdlPeerRequestSlot(pending, fifth));
    assert(awdlPeerRequestSlot(pending, expired) == &pending[1]);
    assert(!cancelAwdlPeerRequest(pending, fifth) && cancelAwdlPeerRequest(pending, expired));
    assert(!awdlPeerRequestsFull(pending));
    const uint8_t fourth[6] = {2,0,0,0,0,4};
    auto *duplicate = awdlPeerRequestSlot(pending, fourth);
    assert(duplicate && duplicate->used);
    auto *next = awdlPeerRequestSlot(pending, fifth);
    assert(next && !next->used);
    next->used = true;
    memcpy(next->mac, fifth, 6u);
    // Refilling a cancelled slot or repeating the first address must
    // never take the next turn away from an earlier queued peer.
    assert(takeAwdlPeerRequest(pending, false, mac) && mac[5] == 1);
    auto *again = awdlPeerRequestSlot(pending, mac);
    assert(again && !again->used);
    again->used = true;
    memcpy(again->mac, mac, 6u);
    const uint8_t remaining[] = {3, 4, 5, 1};
    for (auto id : remaining) {
        assert(takeAwdlPeerRequest(pending, false, mac));
        assert(mac[5] == id);
    }
    assert(!takeAwdlPeerRequest(pending, false, mac));

    // Five registrations, four slots. Refreshing the first four on every
    // pass must still give the fifth a turn on the first available slot.
    sheng_awdl_nodes nodes{};
    sheng_awdl_nodes_down(&nodes, 1);
    opd_awdl_status status{};
    status.enabled = 1;
    for (uint8_t round = 1; round <= 5; ++round) {
        for (uint8_t i = 1; i <= (round == 1 ? 5 : 4); ++i) {
            mac[5] = i;
            sheng_awdl_nodes_ppp_done(&nodes, mac);
        }
        sheng_awdl_nodes_update(&nodes, &status);
        sheng_awdl_node_event events[5]{};
        const auto n = sheng_awdl_nodes_take_events(&nodes, events, 5);
        for (uint32_t i = 0; i < n; ++i) {
            const auto *addr = events[i].mac;
            auto *request = awdlPeerRequestSlot(pending, addr);
            if (!request) continue;
            assert(events[i].needs_hw && sheng_awdl_nodes_finish_hw(&nodes, addr, OPD_AWDL_PEER_QUEUED));
            request->used = true;
            memcpy(request->mac, addr, 6u);
            (void)sheng_awdl_nodes_claim(&nodes, addr);
        }
        sheng_awdl_nodes_finish_batch(&nodes);
        assert(takeAwdlPeerRequest(pending, false, mac) && mac[5] == round);
    }
}

// A successful enqueue transfers ownership to the driver. A failed attempt
// must not let a younger packet replace one that has never been submitted.
static void test_awdl_tx_retry_ownership() {
    AwdlTxQueue<4> actions;
    AwdlTxCounters c;
    assert(actions.push() == 0 && actions.push() == 1);
    const auto first = actions.head;
    for (unsigned i = 0; i != 3; ++i) {
        assert(!actions.finish(first, AwdlPost::Busy, c));
        assert(actions.count == 2 && actions.front() == 0);
    }
    assert(actions.push() == 2 && actions.push() == 3 && actions.push() == -1);
    assert(actions.finish(first, AwdlPost::Sent, c));
    assert(actions.push() == 0 && actions.front() == 1);
    assert(!actions.finish(first, AwdlPost::Sent, c));
    assert(actions.count == 4);
    assert(actions.finish(actions.head, AwdlPost::Rejected, c));
    assert(actions.finish(actions.head, AwdlPost::Invalid, c));
    assert(actions.front() == 3 && actions.count == 2);
    const auto stale = actions.head;
    actions.reset(c);
    assert(actions.push() >= 0 && !actions.finish(stale, AwdlPost::Sent, c));
    assert(actions.count == 1 && c.cancelled == 2 && c.busy == 3);
    assert(c.rejected == 1 && c.invalid == 1);

    // Slot zero can be reused both after expiry and across link reset.
    const uint8_t peer[] = {2, 3, 4, 5, 6, 7};
    AwdlWakeQueueMeta wq;
    auto ready = [](const uint8_t *) { return true; };
    assert(wq.pushSlot(peer, 100) == 0);
    const auto seq = wq.slots[0].seq;
    assert(!wq.finish(0, seq, AwdlPost::Busy, c));
    assert(wq.pushSlot(peer, 101) == 1);
    assert(wq.pickOldestReady(1299, 1200, ready) == 0);
    uint32_t expired = 0;
    assert(wq.pickOldestReady(1300, 1200, ready, &expired) == 1 && expired == 1);
    assert(wq.pushSlot(peer, 1300) == 0);
    assert(!wq.finish(0, seq, AwdlPost::Sent, c));
    assert(wq.finish(1, wq.slots[1].seq, AwdlPost::Sent, c));
    const auto pending = wq.slots[0].seq;
    wq.resetAll(&c);
    assert(wq.pushSlot(peer, 1310) == 0);
    assert(!wq.finish(0, pending, AwdlPost::Sent, c));
    assert(wq.hasPendingForPeer(peer) && c.cancelled == 3);
    assert(wq.finish(0, wq.slots[0].seq, AwdlPost::Sent, c));
    assert(!wq.hasPendingForPeer(peer));
}

static size_t buildAwdlSvcTlv(uint8_t *out, size_t cap, const char *name, size_t n, uint8_t rr) {
    const uint8_t valueLen = rr == SHENG_AWDL_RR_SRV ? 7 : 1;
    const size_t total = n + 11 + valueLen;
    assert(total <= cap);
    memset(out, 0, total);
    out[0] = 2;
    out[1] = uint8_t(n + 8 + valueLen);
    out[3] = uint8_t(n + 2);
    memcpy(out + 5, name, n);
    out[n + 5] = rr;
    out[n + 6] = 1;
    out[n + 7] = valueLen;
    return total;
}

static void applyAwdlSvcBundle(sheng_awdl_ioctl_state &s, const char *type, bool remove = false) {
    for (uint8_t rr : {SHENG_AWDL_RR_PTR, SHENG_AWDL_RR_SRV, SHENG_AWDL_RR_TXT}) {
        const std::string name = (rr == SHENG_AWDL_RR_PTR ? "" : "\x01x") + std::string(type) + "\xc0\x0c";
        uint8_t rec[80];
        const size_t len = buildAwdlSvcTlv(rec, sizeof(rec), name.c_str(), name.size() + 1, rr);
        sheng_awdl_service_tlvs_apply(&s, rec, len, remove);
    }
}

static void parkAwdlReceipt(opd_awdl_watch::Receipt &r, uint64_t tMs) {
    using R = opd_awdl_watch::Receipt;
    assert(r.beginStop((tMs + 5) * R::Ms, true));
    r.stopped(true, (tMs + 20) * R::Ms);
}

static void wakeAwdlReceipt(opd_awdl_watch::Receipt &r, uint64_t wakeMs, uint64_t upMs,
                            opd_awdl_watch::Receipt::Reason expectReason = opd_awdl_watch::Receipt::Timeout) {
    using R = opd_awdl_watch::Receipt;
    assert(r.beginWake(wakeMs * R::Ms) && r.view.reason == expectReason);
    r.view.startAt = wakeMs * R::Ms;
    r.view.upAt = upMs * R::Ms;
    r.finished(true, r.view.upAt);
}

// Two resident DNS-SD registrations (_appsvcprepair, _applicationservicepairing)
// plus address/reverse/malformed records. _airdrop._tcp is on-demand active demand.
static void testAwdlResidentServices() {
    using namespace opd_awdl_observe;
    sheng_awdl_ioctl_state s{};
    uint8_t scratch[SHENG_AWDL_SVC_EXPAND_MAX];
    auto levels = [&] { return requests(s, scratch); };
    applyAwdlSvcBundle(s, "\x0e_appsvcprepair");
    applyAwdlSvcBundle(s, "\x1a_applicationservicepairing");
    const uint8_t address[34] = {2,31,0,9,0,3,'p','a','d',0xc0,0x11,0,28,1,16,0,0,0};
    const uint8_t reverse[] = {2,21,0,14,0,1,'0',3,'i','p','6',4,'a','r','p','a',0,12,1,1,0,0,0,0};
    sheng_awdl_service_tlvs_apply(&s, address, sizeof(address), 0);
    sheng_awdl_service_tlvs_apply(&s, reverse, sizeof(reverse), 0);
    const uint8_t bad[] = {2, 11, 0, 4, 0, 64, 0, 28, 1, 1, 0, 0, 0, 0};
    sheng_awdl_service_tlvs_apply(&s, bad, sizeof(bad), 0);
    assert(s.active_service_count == 9);
    assert(!levels());

    Monitor m{};
    m.start(0);
    assert(!m.step(0, 5180, 5745, levels()));
    assert(!m.step(9999, 5180, 5745, levels()));
    assert(m.step(10000, 5180, 5745, levels()) && m.latched);

    // A good record after the bad one must still reach the demand path.
    const auto before = levels();
    const uint8_t quic[] = {2,20,0,13,0,7,'_','a','s','q','u','i','c',0xc0,0x1c,0,12,1,1,0,0,0,0};
    sheng_awdl_service_tlvs_apply(&s, quic, sizeof(quic), 0);
    assert(levels() == bit(Asquic));
    m.changed(10001, before, levels());
    assert(!m.step(10001, 5180, 5745, levels()) && (m.lastMask & (Held | bit(Recent))));
    assert(m.lastPulse == 10001);

    sheng_awdl_service_tlvs_apply(&s, quic, sizeof(quic), 1);
    m.changed(15000, bit(Asquic), levels());
    assert(!levels());
    // _airdrop._tcp 0->1 ADD starts a bounded 30s edge hold (19000..49000) and resets quiet;
    // deleting it early releases the hold immediately and resumes the 10s quiet countdown.
    applyAwdlSvcBundle(s, "\x08_airdrop");
    assert(levels() == bit(Airdrop));
    m.changed(19000, 0, levels());
    assert(!m.step(25000, 5180, 5745, levels()) && !m.latched && (m.lastMask & bit(Airdrop)));
    assert(!m.step(48999, 5180, 5745, levels()) && !m.latched && (m.lastMask & bit(Airdrop)));
    assert(!m.step(49000, 5180, 5745, levels()) && !m.latched && !(m.lastMask & bit(Airdrop)));
    // Removing _airdrop._tcp after the bounded hold already expired does not stall the 10s countdown.
    applyAwdlSvcBundle(s, "\x08_airdrop", true);
    assert(!levels());
    m.changed(50000, bit(Airdrop), levels());
    assert(!m.step(58999, 5180, 5745, levels()) && !m.latched && !(m.lastMask & (Held | bit(Recent))));
    assert(m.step(59000, 5180, 5745, levels()) && m.latched);

    // Exact DNS-SD matching for _airdrop._tcp and _asquic._udp (PTR/SRV/TXT, mixed-case, root or .local)
    // and strict rejection of malformed names, wrong RR types, wrong transport, or non-local domains.
    auto checkRaw = [&](const char *name, size_t n, uint8_t rr, uint32_t expect) {
        sheng_awdl_ioctl_state tmp{};
        tmp.service_tlvs_len = uint16_t(buildAwdlSvcTlv(tmp.service_tlvs, sizeof(tmp.service_tlvs), name, n, rr));
        assert(requests(tmp, scratch) == expect);
    };
    const char adPtrComp[]  = "\x08_airdrop\xc0\x0c";
    const char adPtrFull[]  = "\x08_AiRdRoP\x04_TcP\x05LoCaL";
    const char adPtrNoLoc[] = "\x08_airdrop\x04_tcp";
    const char adInstComp[] = "\x0c" "0123456789ab\x08_airdrop\xc0\x0c";
    const char adInstNoLoc[]= "\x03" "app\x08_airdrop\x04_tcp";
    const char adInstLoc[]  = "\x03" "app\x08_airdrop\x04_tcp\x05local";
    const char quicMixed[]  = "\x07_AsQuIc\xc0\x1c";
    const char quicAsInst[] = "\x07_asquic\x05_http\xc0\x0c";
    checkRaw(adPtrComp, sizeof(adPtrComp), SHENG_AWDL_RR_PTR, bit(Airdrop));
    checkRaw(adPtrFull, sizeof(adPtrFull), SHENG_AWDL_RR_PTR, bit(Airdrop));
    checkRaw(adPtrNoLoc, sizeof(adPtrNoLoc), SHENG_AWDL_RR_PTR, bit(Airdrop));
    checkRaw(adInstComp, sizeof(adInstComp), SHENG_AWDL_RR_SRV, bit(Airdrop));
    checkRaw(adInstComp, sizeof(adInstComp), SHENG_AWDL_RR_TXT, bit(Airdrop));
    checkRaw(adInstNoLoc, sizeof(adInstNoLoc), SHENG_AWDL_RR_SRV, bit(Airdrop));
    checkRaw(adInstNoLoc, sizeof(adInstNoLoc), SHENG_AWDL_RR_TXT, bit(Airdrop));
    checkRaw(adInstLoc, sizeof(adInstLoc), SHENG_AWDL_RR_TXT, bit(Airdrop));
    checkRaw(quicMixed, sizeof(quicMixed), SHENG_AWDL_RR_PTR, bit(Asquic));
    checkRaw(quicAsInst, sizeof(quicAsInst), SHENG_AWDL_RR_TXT, 0);
    // Reject mismatched RR/instance structure, wrong proto, wrong domain, extra labels, bad labels.
    checkRaw(adInstComp, sizeof(adInstComp), SHENG_AWDL_RR_PTR, 0);
    checkRaw(adPtrComp, sizeof(adPtrComp), SHENG_AWDL_RR_SRV, 0);
    checkRaw(adPtrComp, sizeof(adPtrComp), SHENG_AWDL_RR_TXT, 0);
    checkRaw(adInstComp, sizeof(adInstComp), 241, 0);
    checkRaw(adPtrComp, sizeof(adPtrComp), 28, 0);
    const char adUdp[]     = "\x08_airdrop\xc0\x1c";
    const char adAsInst[]  = "\x08_airdrop\x05_http\xc0\x0c";
    const char adSuffix[]  = "\x09_airdrop2\xc0\x0c";
    const char adNonLoc[]  = "\x08_airdrop\x04_tcp\x07" "example\x03" "com";
    const char adOtherDom[]= "\x08_airdrop\x04_tcp\x05other";
    const char adExtraLbl[]= "\x08_airdrop\x04_tcp\x05local\x03" "foo";
    const char adBadLen[]  = "\x40_airdrop\x04_tcp\x05local";
    const char adTrunc[]   = "\x08_airdrop\x04_tc";
    const char adEmbedNul[]= "\x08_airdrop\x04_tcp\x00\x05local";
    const char quicOther[] = "\x07_asquic\x04_udp\x05other";
    for (const auto &badCase : std::initializer_list<std::pair<const char *, size_t>>{
             {adUdp, sizeof(adUdp)}, {adSuffix, sizeof(adSuffix)}, {adNonLoc, sizeof(adNonLoc)},
             {adOtherDom, sizeof(adOtherDom)}, {adExtraLbl, sizeof(adExtraLbl)}, {adBadLen, sizeof(adBadLen)},
             {adTrunc, sizeof(adTrunc)}, {adEmbedNul, sizeof(adEmbedNul)}, {quicOther, sizeof(quicOther)}})
        checkRaw(badCase.first, badCase.second, SHENG_AWDL_RR_PTR, 0);
    checkRaw(adAsInst, sizeof(adAsInst), SHENG_AWDL_RR_TXT, 0);
    checkRaw(adAsInst, sizeof(adAsInst), SHENG_AWDL_RR_SRV, 0);

    // Browse (0x01) + peer_traffic_active edges and broken outer boundary vetoes.
    const uint8_t query[] = {1, 1, 0, 1};
    sheng_awdl_service_tlvs_apply(&s, nullptr, 0, 1);
    sheng_awdl_service_tlvs_apply(&s, query, sizeof(query), 0);
    s.peer_traffic_active = 1;
    assert(levels() == (bit(Browse) | bit(Traffic)));
    m.changed(70003, 0, bit(Browse));
    m.changed(70004, bit(Browse), levels());
    assert(m.lastPulse == 70004);
    m.changed(70005, levels(), 0);
    assert(m.quietFrom == 70005 && m.lastPulse == 70004);
    s.peer_traffic_active = 0;

    // Skip unknown records, unsupported RR types, and oversized inner keys, but veto broken outer lengths.
    const uint8_t assorted[] = {2,1,0,0xff, 1,0,0, 99,2,0,0,0};
    memcpy(s.service_tlvs, assorted, sizeof(assorted));
    s.service_tlvs_len = sizeof(assorted);
    assert(!levels());
    const uint8_t unsupported[] = {2,22,0,15,0,1,'x',7,'_','a','s','q','u','i','c',0xc0,0x1c,0,241,1,1,0,0,0,0};
    memcpy(s.service_tlvs, unsupported, sizeof(unsupported));
    s.service_tlvs_len = sizeof(unsupported);
    assert(!levels());
    const uint8_t keys[] = {2,11,0,4,0,0xc0,0x27,12,1,1,0,0,0,0, 2,2,0,0xff,0xff};
    memcpy(s.service_tlvs, keys, sizeof(keys));
    s.service_tlvs_len = sizeof(keys);
    assert(!levels());
    memcpy(s.service_tlvs, assorted, sizeof(assorted));
    m.start(0);
    for (const auto len : {1u, 2u, 5u, 11u, unsigned(sizeof(s.service_tlvs) + 1)}) {
        s.service_tlvs_len = uint16_t(len);
        assert(levels() == bit(Invalid) && !m.step(10000, 5180, 5745, levels()));
    }
    assert(m.lastMask == bit(Invalid) && !m.latched);
    s.service_tlvs_len = sizeof(assorted);
    assert(m.step(10001, 5180, 5745, levels()));
    std::puts("PASS: 2 resident services idle at 10000 ms, _asquic & _airdrop hold demand, malformed/wrong-RR rejected");
}

// Field timings from the 5180/5745 test. Replay an idle edge, an admission
// cancelled by recent traffic, a timeout and a demand-driven wake.
static void testAwdlAutoPause() {
    using namespace opd_awdl_observe;
    using R = opd_awdl_watch::Receipt;
    R r{};
    Monitor m{};
    AutoPause a{};
    m.start(0);
    auto poll = [&](uint64_t ms, uint32_t veto = 0, uint32_t channel = 5745) {
        m.step(ms, 5180, channel, veto, 7);
        return a.offer(m, r, ms * R::Ms, 7);
    };
    assert(!poll(10000) && !r.live()); // default off, an idle edge alone cannot STOP
    a.start(m, 10000);
    assert(!poll(19999));
    assert(!poll(20000, bit(Scan)));
    assert(!poll(20002, bit(InFlight))); // latched idle is not permission
    assert(poll(20003) && r.view.state == R::Pending);
    r.cancel(R::Unsafe);
    assert(!poll(30002) && poll(30003)); // a fresh full quiet window
    assert(r.beginStop(30003 * R::Ms, true));
    r.stopped(true, 30004 * R::Ms);
    assert(!r.wakeBeforeScan());
    assert(!poll(50000, bit(AwdlDown)) && !r.beginWake(55003 * R::Ms));
    assert(r.beginWake(55004 * R::Ms) && r.view.reason == R::Timeout);
    r.view.upAt = 55037 * R::Ms;
    r.finished(true, r.view.upAt);
    assert(!poll(55038) && !poll(85036));
    assert(!poll(85037, bit(Queued)));
    assert(poll(85038) && r.beginStop(85038 * R::Ms, true));
    r.stopped(true, 85040 * R::Ms);
    r.systemRequest(R::Airdrop, SHENG_A80211_AWDL_PEER_SVC_REQ, 86000 * R::Ms);
    assert(r.wakeBeforeScan() && r.wakeAt == 86000 * R::Ms && !strcmp(r.requestText(), "airdrop+")); // next scan stays queued
    assert(r.beginWake(90000 * R::Ms) && r.view.reason == R::Activity);
    r.finished(false, 90001 * R::Ms, true);
    assert(!poll(150000) && r.view.state == R::Failed && r.waitingReply);
    r = {};
    a.start(m, 160000);
    assert(!poll(180000, 0, 5180)); // same channel
    assert(!poll(200000) && !poll(209999));
    m.note(TxData, 210000);
    assert(!poll(210000) && !poll(219999));
    assert(poll(220000));
    a.stop(r, 220001 * R::Ms);
    assert(!r.live() && !poll(300000));
    a.start(m, 301000);
    assert(poll(311000) && r.beginStop(311000 * R::Ms, true));
    r.stopped(true, 311001 * R::Ms);
    a.stop(r, 312000 * R::Ms);
    assert(r.beginWake(312001 * R::Ms) && r.view.reason == R::Operator);
}

// Regression for the 23:05 PIN-wait false pause: sharingd registers _airdrop._tcp
// on demand via native IOCTL 120. Holding _airdrop._tcp prevents pause past 30s+,
// deleting all _airdrop._tcp records allows idle pause after 10s quiet, and a
// paused AWDL schedules a wake on the next poll on IOCTL 120 ADD _airdrop._tcp.
static void testAwdlAirdropPinWaitAndWake() {
    using namespace opd_awdl_observe;
    using R = opd_awdl_watch::Receipt;
    uint8_t self[6] = {2, 0x23, 0x05, 0, 0, 1};
    sheng_awdl_ioctl_state s{};
    sheng_awdl_state_init(&s, self);
    sheng_awdl_ops ops{};
    ops.configure = [](void *, int, uint32_t) { return 0; };
    const sheng_awdl_errnos errnos = {22, 45};
    uint8_t scratch[SHENG_AWDL_SVC_EXPAND_MAX];
    auto levels = [&] { return requests(s, scratch); };

    // Build and execute a real IOCTL 120 (APPLE80211_IOC_AWDL_PEER_SERVICE_REQUEST).
    auto ioctl120 = [&](const char *name, size_t nameLen, uint8_t rr, bool isDelete, R *pausedReceipt = nullptr,
                        uint64_t atNs = 0) {
        uint8_t req[SHENG_AWDL_PEER_SVC_REQ_HDR_BYTES + 128] = {};
        const size_t tlvLen = buildAwdlSvcTlv(req + SHENG_AWDL_PEER_SVC_REQ_HDR_BYTES, 128, name, nameLen, rr);
        req[0] = 1; // version
        req[10] = isDelete ? 1 : 0;
        req[16] = uint8_t(tlvLen & 0xffu);
        req[17] = uint8_t((tlvLen >> 8) & 0xffu);
        const auto before = levels();
        int32_t val = 0;
        uint32_t len = uint32_t(SHENG_AWDL_PEER_SVC_REQ_HDR_BYTES + tlvLen);
        const int rc = sheng_awdl_handle_ioctl(&s, &ops, &errnos, 1, SHENG_A80211_AWDL_PEER_SVC_REQ, &val, &len, req, len);
        assert(rc == 0);
        const auto after = levels();
        if (pausedReceipt && pausedReceipt->live()) {
            if (const auto kind = classifyWake(before, after))
                pausedReceipt->systemRequest(kind, SHENG_A80211_AWDL_PEER_SVC_REQ, atNs);
        }
        return std::pair<uint32_t, uint32_t>{before, after};
    };

    // Resident baseline: _appsvcprepair + _applicationservicepairing only.
    const char prepair[] = "\x0e_appsvcprepair\xc0\x0c";
    const char appPair[] = "\x1a_applicationservicepairing\xc0\x0c";
    const char adPtr[]   = "\x08_airdrop\xc0\x0c";
    const char adInst[]  = "\x0c" "0123456789ab\x08_airdrop\xc0\x0c";
    ioctl120(prepair, sizeof(prepair), SHENG_AWDL_RR_PTR, false);
    ioctl120(appPair, sizeof(appPair), SHENG_AWDL_RR_PTR, false);
    assert(!levels());

    Monitor m{};
    AutoPause a{};
    R r{};
    m.start(0);
    a.start(m, 0);
    auto poll = [&](uint64_t ms) {
        m.step(ms, 5180, 5745, levels(), 7);
        return a.offer(m, r, ms * R::Ms, 7);
    };

    // 1. Fresh _airdrop._tcp 0->1 ADD via IOCTL 120 starts a 30s edge hold (1000..31000),
    //    followed by normal 10s quiet (31000..41000), without deadlocking while resident.
    assert(!poll(0));
    auto [b0, a0] = ioctl120(adPtr, sizeof(adPtr), SHENG_AWDL_RR_PTR, false);
    assert(b0 == 0 && a0 == bit(Airdrop));
    m.changed(1000, b0, a0);
    ioctl120(adInst, sizeof(adInst), SHENG_AWDL_RR_SRV, false);
    ioctl120(adInst, sizeof(adInst), SHENG_AWDL_RR_TXT, false);
    for (uint64_t t = 2000; t <= 30000; t += 1000) {
        assert(!poll(t) && !r.live() && (m.lastMask & bit(Airdrop)));
    }
    assert(!poll(31000) && !(m.lastMask & bit(Airdrop)) && (m.lastMask & bit(Quiet)));
    m.step(35000, 5180, 5745, bit(Unavailable), 7);
    assert(!poll(40999) && !(m.lastMask & bit(Airdrop)) && !r.live());
    assert(poll(41000) && r.view.state == R::Pending && !r.probePause);
    parkAwdlReceipt(r, 41000);
    assert(r.paused() && r.resume(41100 * R::Ms));
    wakeAwdlReceipt(r, 41105, 41150, R::Operator);

    // 2. Partial delete keeps levels()==bit(Airdrop); deleting the last record clears it.
    auto [b1, a1] = ioctl120(adPtr, sizeof(adPtr), SHENG_AWDL_RR_PTR, true);
    assert(b1 == bit(Airdrop) && a1 == bit(Airdrop));
    m.changed(72000, b1, a1);
    auto [b2, a2] = ioctl120(adInst, sizeof(adInst), SHENG_AWDL_RR_SRV, true);
    assert(b2 == bit(Airdrop) && a2 == bit(Airdrop));
    auto [b3, a3] = ioctl120(adInst, sizeof(adInst), SHENG_AWDL_RR_TXT, true);
    assert(b3 == bit(Airdrop) && a3 == 0);
    m.changed(90000, b3, a3);
    assert(poll(100000) && r.view.state == R::Pending);
    parkAwdlReceipt(r, 100000);
    assert(r.paused());

    // 3. Turning auto on while _airdrop._tcp is ALREADY resident seeds prevAirdrop without a 30s penalty.
    {
        Monitor mRes{};
        AutoPause aRes{};
        R rRes{};
        mRes.start(0);
        aRes.start(mRes, 0);
        mRes.step(100, 5180, 5745, bit(Airdrop), 7);
        assert(!(mRes.lastMask & bit(Airdrop)) && !mRes.airdropActive(100));
        mRes.step(9999, 5180, 5745, bit(Airdrop), 7);
        assert(!aRes.offer(mRes, rRes, 9999 * R::Ms, 7));
        mRes.step(10000, 5180, 5745, bit(Airdrop), 7);
        assert(aRes.offer(mRes, rRes, 10000 * R::Ms, 7) && rRes.view.state == R::Pending);
    }

    // 4. Paused AWDL schedules wake on next poll on IOCTL 120 ADD _airdrop._tcp PTR (compressed).
    auto [b4, a4] = ioctl120(adPtr, sizeof(adPtr), SHENG_AWDL_RR_PTR, false, &r, 101500 * R::Ms);
    assert(b4 == 0 && a4 == bit(Airdrop));
    m.changed(101500, b4, a4);
    assert(r.wakeBeforeScan() && r.first == R::Airdrop && !strcmp(r.requestText(), "airdrop+"));
    assert(r.view.native == SHENG_A80211_AWDL_PEER_SVC_REQ && r.view.nativeAt == 101500 * R::Ms);
    wakeAwdlReceipt(r, 101505, 101560, R::Activity);
    assert(!r.live() && r.view.state == R::Done);

    // 5. Repeat cycle: delete _airdrop._tcp, wait past 30s post-resume hold, then verify SRV-only ADD wakes.
    auto [b5, a5] = ioctl120(adPtr, sizeof(adPtr), SHENG_AWDL_RR_PTR, true);
    assert(b5 == bit(Airdrop) && a5 == 0);
    m.changed(102000, b5, a5);
    assert(!poll(131559) && poll(131560) && r.view.state == R::Pending);
    parkAwdlReceipt(r, 131560);
    assert(r.paused());
    auto [b6, a6] = ioctl120(adInst, sizeof(adInst), SHENG_AWDL_RR_SRV, false, &r, 132000 * R::Ms);
    assert(b6 == 0 && a6 == bit(Airdrop));
    assert(r.wakeBeforeScan() && r.first == R::Airdrop);
    wakeAwdlReceipt(r, 132002, 132050, R::Activity);

    // 6. classifyWake priority & resident non-wake check.
    assert(classifyWake(0, bit(Airdrop)) == R::Airdrop);
    assert(classifyWake(bit(Airdrop), bit(Airdrop)) == R::NoRequest);
    assert(classifyWake(0, bit(Traffic) | bit(Airdrop)) == R::Traffic);
    assert(classifyWake(0, bit(Asquic) | bit(Airdrop)) == R::Asquic);
    assert(classifyWake(0, bit(Airdrop) | bit(Browse)) == R::Airdrop);
    assert(classifyWake(0, bit(Browse)) == R::Browse);
    assert(classifyWake(0, 0, true) == R::Sync);
    assert(classifyWake(0, 0, false) == R::NoRequest);

    // 7. Interleaving race (via shared production observeSet): ADD starts while
    //    receiptLive()==false, worker publishes Pending mid-IOCTL before recordStep/re-read,
    //    then DELETE runs before beginStop. Production observeSet must record first,
    //    re-read receiptLive() after, cancel Pending, and keep STOP blocked.
    auto [b7, a7] = ioctl120(adInst, sizeof(adInst), SHENG_AWDL_RR_SRV, true);
    assert(b7 == bit(Airdrop) && a7 == 0);
    m.changed(132100, b7, a7);
    r = {};
    m.start(200000);
    a.start(m, 200000);
    assert(m.step(210000, 5180, 5745, levels(), 7) && m.latched && !r.live());
    bool recorded = false;
    uint32_t b8 = levels(), a8 = b8;
    assert(b8 == 0 && !r.live());
    observeSet(
        1,
        [&] {
            auto [b, after] = ioctl120(adPtr, sizeof(adPtr), SHENG_AWDL_RR_PTR, false);
            b8 = b;
            a8 = after;
            // Worker publishes Pending mid-IOCTL (ADD entered with receiptLive()==false).
            assert(a.offer(m, r, 210001 * R::Ms, 7) && r.view.state == R::Pending && r.live());
            return classifyWake(b8, a8);
        },
        [&] { recorded = true; m.changed(210001, b8, a8); },
        [&] { assert(recorded); return r.live(); },
        [&](R::Request kind) { r.systemRequest(kind, SHENG_A80211_AWDL_PEER_SVC_REQ, 210002 * R::Ms); });
    assert(b8 == 0 && a8 == bit(Airdrop));
    assert(r.view.state == R::Cancelled && r.view.reason == R::Activity && r.first == R::Airdrop);
    // Subsequent DELETE leaves levels()==0 before wifiReceiptBegin(), yet STOP stays blocked.
    auto [b9, a9] = ioctl120(adPtr, sizeof(adPtr), SHENG_AWDL_RR_PTR, true);
    assert(b9 == bit(Airdrop) && a9 == 0);
    m.changed(210003, b9, a9);
    assert(!r.beginStop(210004 * R::Ms, true) && !r.live());
    assert(!poll(220002) && poll(220003)); // fresh 10s quiet required after DELETE
    std::puts("PASS: _airdrop._tcp resident pauses at 10s, 0->1 ADD wakes + 30s edge hold, DELETE releases to 10s quiet");
}

static void testAwdlIdleDemand() {
    using namespace opd_awdl_observe;
    Monitor m{};
    m.note(TxData, 1);
    assert(!m.step(12000, 5180, 5220, 0) && !m.sampled && !m.input);
    m.start(0);
    uint8_t self[6] = {2, 1}, peer[6] = {2, 2};
    sheng_awdl_ioctl_state s{};
    sheng_awdl_state_init(&s, self);
    uint8_t scratch[SHENG_AWDL_SVC_EXPAND_MAX];
    auto levels = [&] { return requests(s, scratch); };
    sheng_awdl_nodes nodes{};
    sheng_awdl_nodes_ppp_done(&nodes, peer);
    assert(pendingHardware(nodes));
    assert(sheng_awdl_nodes_finish_hw(&nodes, peer, OPD_AWDL_PEER_QUEUED));
    assert(!pendingHardware(nodes)); // Wi-Fi queue now owns the outstanding work
    assert(sheng_awdl_nodes_claim(&nodes, peer) && !pendingHardware(nodes));
    applyAwdlSvcBundle(s, "\x0e_appsvcprepair");
    applyAwdlSvcBundle(s, "\x1a_applicationservicepairing");
    s.active_advertiser_count = 8;
    assert(!levels());
    AwdlEngineState engine{};
    engine.init(self);
    AwdlBuildActionParams sync{};
    sync.srcMac = peer;
    uint8_t frame[512]{};
    uint8_t group[14] = {0x33, 0x33};
    memcpy(group + 6, peer, 6);
    for (unsigned ms = 0; ms < 10000; ++ms) {
        peer[5] = uint8_t(ms % 101);
        sync.subtype = ms % 2 ? kAwdlSubtypePsf : kAwdlSubtypeMif;
        const auto n = buildAwdlActionFrame80211(frame, sizeof(frame), sync);
        assert(n > 24 && isAwdlActionFrame80211(frame, n));
        ParsedAwdlAction parsed{};
        auto *entry = engine.onRxActionBody(frame + 24, n - 24, peer, frame + 16, -40, 5220, ms * 1000, ms, &parsed);
        assert(entry && parsed.complete && !directed(frame + 4, self) && !entry->directedSeen);
        assert(!awdlUnicastToSelf(group, sizeof(group), self) && !directed(peer, self));
        assert(!m.step(ms, 5180, 5220, levels()));
    }
    assert(engine.activePeerCount() == kAwdlMaxPeers && engine.rxPsfTotal == 5000 && engine.rxMifTotal == 5000);
    assert(m.step(10000, 5180, 5220, levels()));
    assert(!m.step(20000, 5180, 5220, 0) && m.latched);
    // A local service can come and go between two worker samples. SET
    // 415 posts a listing. A targeted SET 120 requests an actual action.
    m.start(0);
    m.changed(30, 0, bit(Asquic));
    m.changed(33, bit(Asquic), 0);
    assert(m.lastPulse == 30 && m.quietFrom == 33);
    uint8_t req[24] = {1,0,0,0,2,1,1,1,1,2,0,0,0,0,0,0,4,0,0,0,1,1,0,1};
    assert(isResolveSet(120, req, 24) && !isResolveSet(120, req, 23));
    assert(!isResolveSet(415, req, 12) && !isResolveSet(117, req, 12));
    req[10] = 1;
    assert(!isResolveSet(120, req, 24));
    assert(!m.step(10032, 5180, 5745, 0) && m.step(10033, 5180, 5745, 0));

    // No lost timestamp at the first worker sample after a service withdrawal.
    m.start(0);
    m.changed(9999, 0, bit(Asquic));
    assert(!m.step(10000, 5180, 5745, bit(Asquic)));
    m.changed(10000, bit(Asquic), 0);
    assert(!m.step(10200, 5180, 5745, 0));
    assert(m.step(20000, 5180, 5745, 0));
    assert(m.lastPulse == 9999 && m.quietFrom == 10000);
    // A new radio session on the old channels starts a fresh idle interval.
    assert(!m.step(30000, 5180, 5745, 0, 7) && !m.latched && !(m.lastMask & (Held | bit(Recent))));
    assert(!m.step(39999, 5180, 5745, 0, 7) && m.step(40000, 5180, 5745, 0, 7));

    // Short gaps, silent timeout and a fresh interval after an actual pulse.
    m.start(100);
    m.note(TxData, 101);
    assert(!m.step(3100, 5180, 5745, 0) && (m.lastMask & (Held | bit(Recent))));
    m.note(RxData, 3100);
    assert(!m.step(6099, 5180, 5745, 0) && (m.lastMask & (Held | bit(Recent))));
    assert(!m.step(6100, 5180, 5745, 0) && !m.latched && !(m.lastMask & (Held | bit(Recent))));
    assert(!m.step(13099, 5180, 5745, 0) && m.step(13100, 5180, 5745, 0));
    assert(m.latched && directed(self, self));
    m.note(RxAction, 13101);
    assert(!m.step(33101, 5180, 5745, bit(Directed)) && m.lastMask == bit(Directed));
    assert(m.step(33102, 5180, 5745, 0));
    assert(m.note(Resolve, 33103));
    m.note(TxAction, 33104);
    assert(!m.step(33104, 5180, 5745, 0));
    // Only a new burst requests an early poll, but every packet resets idle.
    for (unsigned i = 0; i < 1000; ++i) assert(m.note(TxData, 33105 + i) == (i == 0));
    assert(m.quietFrom == 34104 && !m.step(44103, 5180, 5745, 0));
    assert(m.step(44104, 5180, 5745, 0));

    m.start(10);
    assert(!m.step(20000, 5220, 5220, 0) && (m.lastMask & bit(Same)));
    assert(!m.step(20001, 2437, 5220, 0));
    const auto guards = bit(Scan) | bit(Join) | bit(Keys) | bit(Reconnect) | bit(Reply) |
                        bit(PeerWork) | bit(Queued) | bit(InFlight);
    assert(!m.step(30001, 2437, 5220, guards) && m.lastMask == guards);
    assert(m.step(30002, 2437, 5220, 0));
    assert(!m.step(40002, 2437, 5220, bit(Sleep) | bit(Recovery)));
    assert(!m.step(50002, 2437, 5220, 0) && !m.latched && !(m.lastMask & (Held | bit(Recent))));
    assert(!m.step(51000, 5180, 5220, 0) && !m.step(60999, 5180, 5220, 0));
    assert(m.step(61000, 5180, 5220, 0));
    const auto seen = m.quietFrom;
    m.stop();
    m.note(TxAction, 80000);
    assert(!m.step(90000, 5180, 5220, 0) && m.quietFrom == seen);
    m.start(90001);
    assert(!m.sampled && !m.latched && !m.step(90001, 5180, 5220, 0));
    assert(!m.step(100001, 5180, 5220, bit(Unavailable)));
    assert(!m.step(100002, 5180, 5220, bit(Invalid)));
    assert(!m.step(90000, 5180, 5220, 0)); // stale clock cannot underflow the idle wait
    assert(!m.step(99999, 5180, 5220, 0) && m.step(100000, 5180, 5220, 0));
    std::puts("PASS: AWDL idle demand (10000 PSF/MIF, service edges, 3s/10s, guards, same channel, off)");
}

static void testAwdlShortProbeCycle() {
    using namespace opd_awdl_observe;
    using R = opd_awdl_watch::Receipt;
    R r{};
    Monitor m{};
    AutoPause a{};
    m.start(0);
    a.start(m, 0);

    auto stepOffer = [&](uint64_t ms, uint32_t veto = 0, uint32_t sta = 5180, uint32_t awdl = 5745, uint64_t run = 7) {
        const bool fromTimeout = r.timeoutWake() && r.run == run && r.staMhz == sta;
        m.step(ms, sta, awdl, veto, run, fromTimeout, r.view.upAt);
        return a.offer(m, r, ms * R::Ms, run);
    };
    auto timeoutCycle = [&](uint64_t stoppedMs, uint64_t run = 7) {
        assert(!stepOffer(stoppedMs + 10000, bit(AwdlDown), 5180, 5745, run) && !m.probing);
        assert(!r.beginWake((stoppedMs + 24999) * R::Ms));
        wakeAwdlReceipt(r, stoppedMs + 25000, stoppedMs + 25040);
    };

    // 1. Cold start requires full 10s quiet, then pauses for 25s -> Timeout wake enters 2.2s Probe.
    assert(!stepOffer(9999));
    assert(stepOffer(10000) && r.view.state == R::Pending);
    parkAwdlReceipt(r, 10000);
    timeoutCycle(10020);
    assert(r.timeoutWake() && r.holdDuration(true) == R::Probe && r.holdDuration(false) == R::Hold);
    assert(!stepOffer(35100) && m.probing && m.probeCount == 1 && m.probePromos == 0);
    assert(!stepOffer(37299) && m.probing && (m.lastMask & bit(Quiet)));
    assert(stepOffer(37300) && r.view.state == R::Pending && r.probePause && !m.probing);
    parkAwdlReceipt(r, 37300);

    // 2. Real demand arriving during Waking window (after Timeout) vetoes Probe -> full 30s Hold + 10s Quiet.
    assert(!stepOffer(50000, bit(AwdlDown)));
    assert(r.beginWake(62320 * R::Ms) && r.view.reason == R::Timeout);
    r.view.startAt = 62320 * R::Ms;
    r.systemRequest(R::Airdrop, 120, 62330 * R::Ms); // arrives mid-Waking
    assert(r.demandSeen && !r.first && r.view.reason == R::Timeout);
    r.view.upAt = 62360 * R::Ms;
    r.finished(true, r.view.upAt);
    assert(!r.timeoutWake() && r.holdDuration(true) == R::Hold);
    assert(!stepOffer(62400) && !m.probing && m.probeCount == 1);
    assert(!stepOffer(92359) && stepOffer(92360) && r.view.state == R::Pending && !r.probePause);
    parkAwdlReceipt(r, 92360);

    // 3. Hard demand (Resolve) arriving in upAt..first-sample gap promotes Probe -> 30s Hold + 10s Quiet.
    timeoutCycle(92380);
    assert(r.timeoutWake());
    m.note(Resolve, 117450);
    assert(!stepOffer(117500) && !m.probing && m.probePromos == 1 && (m.lastMask & bit(Recent)));
    assert(!stepOffer(147419) && stepOffer(147420) && r.view.state == R::Pending);
    parkAwdlReceipt(r, 147420);

    // 4. Mid-Probe short RxData/TxData burst extends Probe by ProbeQuietMs (1.2s) then re-pauses.
    timeoutCycle(147440);
    assert(!stepOffer(172500) && m.probing && m.probeCount == 2 && m.probePromos == 1);
    m.note(RxData, 173400);
    m.note(TxData, 173410);
    m.note(RxData, 174900);
    assert(m.probing && m.probeDataSeen && m.probePromos == 1);
    assert(!stepOffer(174950) && m.probing && (m.lastMask & bit(Recent)));
    assert(!stepOffer(176099) && m.probing && (m.lastMask & bit(Recent)));
    assert(stepOffer(176100) && r.view.state == R::Pending && r.probePause && !m.probing && m.probePromos == 1);
    parkAwdlReceipt(r, 176100);

    // 4b. Sustained RxData/TxData active past ProbeMaxMs (5.0s) escalates cleanly to full 30s Hold.
    timeoutCycle(176120);
    assert(!stepOffer(201200) && m.probing && m.probeCount == 3 && m.probePromos == 1);
    for (uint64_t t = 202000; t <= 206000; t += 800) {
        m.note(RxData, t);
        assert(!stepOffer(t + 50));
    }
    assert(m.probing && m.probePromos == 1);
    m.note(TxData, 206150);
    assert(!stepOffer(206200) && !m.probing && m.probePromos == 2 && (m.lastMask & bit(Recent)));
    assert(!stepOffer(231159) && stepOffer(231160) && r.view.state == R::Pending && !r.probePause);
    parkAwdlReceipt(r, 231160);

    // 5. Mid-Probe Directed veto promotes Probe -> 30s Hold immediately.
    timeoutCycle(231180);
    assert(!stepOffer(256300) && m.probing && m.probeCount == 4);
    assert(!stepOffer(257200, bit(Directed)) && !m.probing && m.probePromos == 3);
    assert(!stepOffer(286219) && stepOffer(286220) && r.view.state == R::Pending);
    parkAwdlReceipt(r, 286220);

    // 6. auto off -> on ignores stale upAt (cannot inherit prior Timeout wake into Probe).
    timeoutCycle(286240);
    a.stop(r, 311290 * R::Ms);
    m.stop();
    m.start(311400);
    a.start(m, 311400, r.view.upAt);
    assert(!stepOffer(311400, bit(AwdlDown)));
    assert(!stepOffer(311500) && !m.probing);
    assert(!stepOffer(321499) && !stepOffer(341279) && stepOffer(341280));

    // 7. Cross-context & unusable-gap permanent consumption of probeUpAt:
    //    (a) STA channel roam or AWDL run change on resumeEdge permanently consumes upAt.
    parkAwdlReceipt(r, 341280);
    timeoutCycle(341300);
    assert(!stepOffer(366400, 0, 5180, 5745, 8) && !m.probing);
    assert(!stepOffer(366500, bit(AwdlDown), 5180, 5745, 8) && !m.probing);
    assert(!stepOffer(366600, 0, 5180, 5745, 8) && !m.probing);
    assert(!stepOffer(376599, 0, 5180, 5745, 8) && !stepOffer(396339, 0, 5180, 5745, 8));
    assert(stepOffer(396340, 0, 5180, 5745, 8) && r.view.state == R::Pending);

    //    (b) Gap hard demand (Resolve) followed by an unusable sample permanently consumes upAt.
    parkAwdlReceipt(r, 396340);
    timeoutCycle(396360, 8);
    m.note(Resolve, 421420);
    assert(!stepOffer(421500, bit(StaDown), 5180, 5745, 8) && !m.probing);
    assert(!stepOffer(421600, 0, 5180, 5745, 8) && !m.probing);
    assert(!stepOffer(431599, 0, 5180, 5745, 8) && !stepOffer(451399, 0, 5180, 5745, 8));
    assert(stepOffer(451400, 0, 5180, 5745, 8) && r.view.state == R::Pending);

    //    (c) Waking input(Data) vetoes Probe, and mid-Probe Airdrop 0->1 ADD promotes Probe -> 30s Hold.
    parkAwdlReceipt(r, 451400);
    assert(!stepOffer(465000, bit(AwdlDown), 5180, 5745, 8));
    assert(r.beginWake(476420 * R::Ms) && r.view.reason == R::Timeout);
    r.view.startAt = 476420 * R::Ms;
    r.input(R::Data, 476430 * R::Ms);
    assert(r.demandSeen && !r.view.dataAt && r.view.reason == R::Timeout);
    r.view.upAt = 476460 * R::Ms;
    r.finished(true, r.view.upAt);
    assert(!r.timeoutWake() && !stepOffer(476500, 0, 5180, 5745, 8) && !m.probing);
    assert(!stepOffer(506459, 0, 5180, 5745, 8) && stepOffer(506460, 0, 5180, 5745, 8));
    parkAwdlReceipt(r, 506460);
    timeoutCycle(506480, 8);
    assert(!stepOffer(531600, 0, 5180, 5745, 8) && m.probing);
    m.changed(532200, 0, bit(Airdrop));
    assert(!m.probing && m.airdropActive(532200));
    assert(!stepOffer(532300, bit(Airdrop), 5180, 5745, 8));
    m.changed(532700, bit(Airdrop), 0);
    assert(!m.airdropActive(532700));
    assert(!stepOffer(561519, 0, 5180, 5745, 8) && stepOffer(561520, 0, 5180, 5745, 8));

    //    (d) Gap RxData on Timeout wake enters Probe with probeDataSeen=true and re-pauses at 2.2s if silent.
    parkAwdlReceipt(r, 561520);
    timeoutCycle(561540, 8);
    m.note(RxData, 586590);
    assert(!stepOffer(586600, 0, 5180, 5745, 8) && m.probing && m.probeDataSeen);
    assert(!stepOffer(587789, 0, 5180, 5745, 8) && (m.lastMask & bit(Recent)));
    assert(!stepOffer(588799, 0, 5180, 5745, 8) && (m.lastMask & bit(Quiet)));
    assert(stepOffer(588800, 0, 5180, 5745, 8) && r.view.state == R::Pending && r.probePause);

    //    (e) Stale snapshot vs concurrent IOCTL DELETE race (freshSvc=false) + rejected Probe fallback to 10s.
    {
        Monitor ms{};
        AutoPause as{};
        R rs{};
        ms.start(0);
        as.start(ms, 0);
        ms.step(100, 5180, 5745, bit(Airdrop), 11);
        assert(!ms.airdropActive(100));
        ms.step(10000, 5180, 5745, bit(Airdrop), 11);
        assert(as.offer(ms, rs, 10000 * R::Ms, 11));
        parkAwdlReceipt(rs, 10000);
        ms.step(20000, 5180, 5745, bit(AwdlDown) | bit(Airdrop), 11);
        wakeAwdlReceipt(rs, 35020, 35060);
        ms.step(35100, 5180, 5745, bit(Airdrop), 11, rs.timeoutWake(), rs.view.upAt, true);
        assert(ms.probing && ms.probeCount == 1 && ms.probePromos == 0);
        const uint32_t seqBefore = ms.changeSeq;
        ms.changed(35500, bit(Airdrop), 0);
        assert(ms.changeSeq != seqBefore && ms.probing && ms.probePromos == 0 && ms.quietFrom == 35100);
        ms.step(35501, 5180, 5745, bit(Airdrop), 11, rs.timeoutWake(), rs.view.upAt, seqBefore == ms.changeSeq);
        assert(ms.probing && ms.probePromos == 0 && !ms.airdropActive(35501));
        ms.step(37300, 5180, 5745, 0, 11, rs.timeoutWake(), rs.view.upAt, true);
        assert(as.offer(ms, rs, 37300 * R::Ms, 11) && rs.probePause && rs.view.state == R::Pending);
        assert(!rs.beginStop(37305 * R::Ms, false) && rs.view.state == R::Cancelled && !ms.probing);
        ms.step(47299, 5180, 5745, 0, 11);
        assert(!as.offer(ms, rs, 47299 * R::Ms, 11));
        ms.step(47300, 5180, 5745, 0, 11);
        assert(as.offer(ms, rs, 47300 * R::Ms, 11) && !rs.probePause);
    }

    //    (f) Shared rxTxBusy helper + late/deferred Probe packets + snapshot-only Airdrop transitions.
    assert(dataQuietMs(true) == Monitor::ProbeQuietMs && dataQuietMs(false) == Monitor::ActiveMs);
    assert(rxTxBusy(10000, 11199, true) && !rxTxBusy(10000, 11200, true) && rxTxBusy(11201, 11200, true));
    assert(rxTxBusy(10000, 12999, false) && !rxTxBusy(10000, 13000, false) && !rxTxBusy(0, 10000, true));
    {
        Monitor ml{};
        AutoPause al{};
        R rl{};
        ml.start(0);
        al.start(ml, 0);
        ml.step(100, 5180, 5745, 0, 12);
        ml.step(1000, 5180, 5745, bit(Airdrop), 12);
        assert(ml.airdropActive(1000) && (ml.lastMask & bit(Airdrop)));
        ml.step(2000, 5180, 5745, 0, 12);
        assert(!ml.airdropActive(2000) && !(ml.lastMask & bit(Airdrop)));
        ml.step(11999, 5180, 5745, 0, 12);
        assert(!al.offer(ml, rl, 11999 * R::Ms, 12));
        ml.step(12000, 5180, 5745, 0, 12);
        assert(al.offer(ml, rl, 12000 * R::Ms, 12));
        parkAwdlReceipt(rl, 12000);
        ml.step(20000, 5180, 5745, bit(AwdlDown), 12);
        wakeAwdlReceipt(rl, 37020, 37060);
        ml.step(37100, 5180, 5745, 0, 12, rl.timeoutWake(), rl.view.upAt, true);
        assert(ml.probing);
        ml.note(RxData, 39200);
        ml.step(39300, 5180, 5745, 0, 12, rl.timeoutWake(), rl.view.upAt, true);
        assert(ml.probing && (ml.lastMask & bit(Recent)));
        ml.step(40400, 5180, 5745, bit(Scan), 12, rl.timeoutWake(), rl.view.upAt, true);
        assert(ml.probing && (ml.lastMask == bit(Scan)));
        ml.note(RxData, 42099);
        ml.step(42100, 5180, 5745, 0, 12, rl.timeoutWake(), rl.view.upAt, true);
        assert(!ml.probing && ml.probePromos == 1 && (ml.lastMask & bit(Recent)));
    }

    // 8. SET 415 Presence wake, parked non-directed TX drop, and OPD_AWDL_PEER_EXPIRED_IDLE.
    r = {};
    assert(r.pause(600000 * R::Ms, 9, 5180));
    parkAwdlReceipt(r, 600000);
    r.systemRequest(R::Presence, 415, 601000 * R::Ms);
    assert(r.wakeBeforeScan() && r.first == R::Presence && !strcmp(r.requestText(), "presence+"));
    assert(r.beginWake(601005 * R::Ms) && r.view.reason == R::Activity && !r.timeoutWake());

    assert(awdlShouldDropParkedTx(true, false) && !awdlShouldDropParkedTx(true, true));
    assert(!awdlShouldDropParkedTx(false, false) && !awdlShouldDropParkedTx(false, true));

    const uint8_t macA[6] = {2, 0xaa, 0, 0, 0, 1}, macB[6] = {2, 0xbb, 0, 0, 0, 2};
    opd_awdl_status sAnn{}, sEmpty{};
    sAnn.enabled = sEmpty.enabled = 1;
    sAnn.peer_count = 1;
    memcpy(sAnn.peers[0].mac, macA, 6);
    sheng_awdl_node_event evs[4]{};
    auto announceNode = [&](sheng_awdl_nodes &nd, const uint8_t mac[6]) {
        sheng_awdl_nodes_ppp_done(&nd, mac);
        sheng_awdl_nodes_update(&nd, &sAnn);
        assert(sheng_awdl_nodes_take_events(&nd, evs, 4) == 1 && evs[0].kind == SHENG_AWDL_NODE_PRESENT);
        assert(sheng_awdl_nodes_finish_hw(&nd, mac, OPD_AWDL_PEER_QUEUED));
        assert(sheng_awdl_nodes_claim(&nd, mac));
        sheng_awdl_nodes_finish_batch(&nd);
    };
    sheng_awdl_nodes nodes{};
    announceNode(nodes, macA);
    sheng_awdl_nodes_ppp_done(&nodes, macA);
    assert(pendingHardware(nodes));
    assert(sheng_awdl_nodes_finish_hw(&nodes, macA, OPD_AWDL_PEER_EXPIRED_IDLE) && pendingHardware(nodes));
    sheng_awdl_nodes_update(&nodes, &sEmpty);
    assert(pendingHardware(nodes) && sheng_awdl_nodes_take_events(&nodes, evs, 4) == 2);
    assert(evs[0].kind == SHENG_AWDL_NODE_ABSENT && evs[1].kind == SHENG_AWDL_NODE_PRESENT && evs[1].needs_hw);
    sheng_awdl_nodes_finish_batch(&nodes);
    sheng_awdl_nodes_ppp_done(&nodes, macB);
    assert(sheng_awdl_nodes_finish_hw(&nodes, macB, OPD_AWDL_PEER_QUEUED) && sheng_awdl_nodes_claim(&nodes, macB));
    assert(sheng_awdl_nodes_finish_hw(&nodes, macB, OPD_AWDL_PEER_EXPIRED_IDLE));
    assert(sheng_awdl_nodes_take_events(&nodes, evs, 4) == 1 && evs[0].kind == SHENG_AWDL_NODE_ABSENT);

    // Queued stale PRESENT is dropped before ABSENT when OPD_AWDL_PEER_EXPIRED_IDLE preserves PENDING_HW.
    {
        AwdlEngineState eng{};
        uint8_t self2[6] = {2, 1, 2, 3, 4, 5}, f[512]{};
        eng.init(self2);
        AwdlBuildActionParams bp{};
        bp.subtype = kAwdlSubtypePsf;
        bp.srcMac = macA;
        const uint32_t flen = buildAwdlActionFrame80211(f, sizeof(f), bp);
        ParsedAwdlAction parsed{};
        assert(eng.onRxActionBody(f + 24, flen - 24, macA, f + 16, -40, 5745, 1000, 1000, &parsed));
        sheng_awdl_nodes n2{};
        announceNode(n2, macA);
        sheng_awdl_nodes_ppp_done(&n2, macA);
        sheng_awdl_nodes_update(&n2, &sAnn);
        assert(n2.event_count == 1 && n2.events[0].kind == SHENG_AWDL_NODE_PRESENT && n2.events[0].needs_hw);
        assert(pendingHardware(n2));
        uint8_t expMacs[kAwdlMaxPeers][6]{};
        assert(eng.expirePeers(22000, kAwdlPeerTimeoutMs, expMacs, kAwdlMaxPeers) == 1 && !memcmp(expMacs[0], macA, 6));
        assert(sheng_awdl_nodes_finish_hw(&n2, expMacs[0], OPD_AWDL_PEER_EXPIRED_IDLE));
        assert(n2.event_count == 1 && n2.events[0].kind == SHENG_AWDL_NODE_ABSENT && pendingHardware(n2));
        sheng_awdl_nodes_update(&n2, &sEmpty);
        assert(pendingHardware(n2) && sheng_awdl_nodes_take_events(&n2, evs, 4) == 2);
        assert(evs[0].kind == SHENG_AWDL_NODE_ABSENT && evs[1].kind == SHENG_AWDL_NODE_PRESENT && evs[1].needs_hw);
    }
    std::puts("PASS: AWDL short-probe 25s/2.2s cycle, Waking/gap/mid-Probe promotions, SET 415, parked drop, idle expiry");
}

static void testAwdlStaLoadGating() {
    using namespace opd_awdl_observe;
    using R = opd_awdl_watch::Receipt;

    // 1. Exact threshold & hysteresis boundaries (24 Mbps enter / 16 Mbps exit; 3s enter / 2s exit).
    {
        StaLoad sl{};
        uint64_t bytes = 0;
        auto pushHeavy = [&](uint64_t t0, uint32_t gen) {
            for (uint64_t t = t0; t <= t0 + 2000; t += 1000) { bytes += 4000000; sl.update(t, bytes, gen, true); }
            assert(sl.heavy);
        };
        assert(!sl.update(1000, 0, 1, true) && sl.primed && !sl.heavy);
        assert(!sl.update(1999, 5000000, 1, true) && sl.lastMs == 1000 && sl.lastBytes == 0);
        bytes = 2999999;
        assert(!sl.update(2000, bytes, 1, true) && !sl.heavy && sl.qualifyingMs == 0);
        bytes += 3000000; assert(!sl.update(3000, bytes, 1, true) && sl.qualifyingMs == 1000);
        bytes += 3000000; assert(!sl.update(4000, bytes, 1, true) && sl.qualifyingMs == 2000);
        bytes += 2500000; assert(!sl.update(5000, bytes, 1, true) && !sl.heavy && sl.qualifyingMs == 0);
        bytes += 3000000; assert(!sl.update(6000, bytes, 1, true));
        bytes += 3000000; assert(!sl.update(7000, bytes, 1, true));
        bytes += 3000000; assert(sl.update(8000, bytes, 1, true) && sl.heavy && sl.lastKbps == 24000 && !sl.qualifyingMs);
        bytes += 2000000; assert(sl.update(9000, bytes, 1, true) && sl.heavy && !sl.qualifyingMs);
        bytes += 1999999; assert(sl.update(10000, bytes, 1, true) && sl.heavy && sl.qualifyingMs == 1000);
        bytes += 2000000; assert(sl.update(11000, bytes, 1, true) && sl.heavy && !sl.qualifyingMs);
        bytes += 1500000; assert(sl.update(12000, bytes, 1, true) && sl.heavy && sl.qualifyingMs == 1000);
        bytes += 1500000; assert(!sl.update(13000, bytes, 1, true) && !sl.heavy && sl.lastKbps == 12000);
        pushHeavy(14000, 1);
        bytes += 4000000;
        assert(!sl.update(17000, bytes, 2, true) && !sl.heavy && sl.joinGen == 2); // joinGen change resets
        pushHeavy(18000, 2);
        bytes += 20000000;
        assert(!sl.update(22501, bytes, 2, true) && !sl.heavy); // dt=2501ms > MaxWindowMs resets
        bytes += 10000000;
        assert(!sl.update(25501, bytes, 2, true) && !sl.heavy && !sl.qualifyingMs); // 3s gap resets
        bytes += 10000000;
        assert(!sl.update(27901, bytes, 2, true) && !sl.heavy && sl.qualifyingMs == StaLoad::WindowMs); // dt=2.4s caps at 1s
        assert(!sl.update(28901, bytes, 2, true) && !sl.heavy && !sl.qualifyingMs);
        pushHeavy(29901, 2);
        bytes -= 1;
        assert(!sl.update(32901, bytes, 2, true) && !sl.heavy); // counter rollback resets
        pushHeavy(33901, 2);
        assert(!sl.update(36901, bytes + 4000000, 2, false) && !sl.heavy && !sl.primed); // staUp=false resets
    }

    // 2. End-to-end production helper (evaluateStaLoad + stepGated).
    {
        Monitor m{};
        AutoPause a{};
        R r{};
        m.start(1000);
        a.start(m, 1000);
        uint64_t bytes = 100000;
        auto tick = [&](R &rc, uint64_t t, uint32_t veto = 0, bool usable = true, bool valid = true, bool timeout = false) {
            const bool h = a.evaluateStaLoad(rc, t, valid ? bytes : 0, 1, usable, valid);
            return a.stepGated(m, rc, t * R::Ms, t, 5180, 5745, veto, 7, 7, timeout, rc.view.upAt, true, usable, h);
        };
        for (uint64_t t = 1000; t <= 13000; t += 1000) {
            assert(!tick(r, t) && !r.live() && (m.lastMask & bit(StaLight)));
        }
        assert(!(m.lastMask & bit(Quiet))); // 10s AWDL idle accumulated during light load

        for (uint64_t t = 14000; t <= 15000; t += 1000) { bytes += 4000000; assert(!tick(r, t)); }
        bytes += 4000000;
        assert(tick(r, 16000) && r.view.state == R::Pending);
        assert(a.evaluateStaLoad(r, 16100, 0, 1, true, false)); // contended txLock passes bytes=0, must keep heavy
        assert(!tick(r, 16100, bit(Unavailable), true, false) && r.view.state == R::Pending);

        parkAwdlReceipt(r, 16000);
        bytes += 35000000;
        assert(!tick(r, 17000, bit(AwdlDown)) && r.paused() && r.view.reason == R::None);
        assert(a.evaluateStaLoad(r, 18000, bytes, 1, true, true));
        assert(!tick(r, 19000, bit(AwdlDown)) && r.paused() && r.view.reason == R::StaLight && !strcmp(r.reasonText(), "sta_light"));
        wakeAwdlReceipt(r, 19010, 19043, R::StaLight);
        assert(r.view.state == R::Done && !r.timeoutWake());

        assert(!tick(r, 19100));
        for (uint64_t t = 50000; t <= 53000; t += 1000) { bytes += 4000000; tick(r, t); }
        assert(r.view.state == R::Pending);
        parkAwdlReceipt(r, 53000);
        bytes += 30000000;
        assert(!tick(r, 54000, bit(AwdlDown)));
        for (uint64_t t = 56000; t <= 78000; t += 2000) { bytes += 60000000; assert(a.evaluateStaLoad(r, t, bytes, 1, true, true)); }
        r.expire(78020 * R::Ms);
        wakeAwdlReceipt(r, 78020, 78050);
        assert(r.timeoutWake());
        const uint64_t promosBefore = m.probePromos;
        assert(!tick(r, 78100, 0, true, true, true) && m.probing && m.probeCount == 1);
        assert(a.evaluateStaLoad(r, 79000, bytes, 1, true, true));
        assert(!tick(r, 80000, 0, true, true, true) && !m.probing && m.probePromos == promosBefore && !r.live());
        assert(!tick(r, 81000, 0, true, true, true) && !r.live());

        // Pending cancelled directly by StaLight when usable; unusable STA preserves Pending/Paused reasons.
        R r2{}, r3{}, r4{};
        assert(r2.pause(200000 * R::Ms, 7, 5180) && !tick(r2, 200100));
        assert(r2.view.state == R::Cancelled && r2.view.reason == R::StaLight);
        assert(r3.pause(210000 * R::Ms, 7, 5180) && !tick(r3, 210100, bit(Recovery), false));
        assert(r3.view.state == R::Pending && r3.view.reason == R::None);
        parkAwdlReceipt(r3, 210105);
        assert(!tick(r3, 210200, bit(AwdlDown) | bit(Keys), false) && r3.paused() && r3.view.reason == R::None);
        // Receipt::Failed clears StaLoad and prevents re-priming while Failed.
        assert(r4.pause(220000 * R::Ms, 7, 5180) && r4.beginStop(220010 * R::Ms, true));
        a.staLoad.primed = a.staLoad.heavy = true;
        r4.stopped(false, 220020 * R::Ms);
        assert(r4.view.state == R::Failed);
        assert(!a.evaluateStaLoad(r4, 221000, bytes + 8000000, 1, true, true) && !a.staLoad.primed && !a.staLoad.heavy && !a.staLoad.lastKbps);
        assert(!a.evaluateStaLoad(r4, 222000, bytes + 16000000, 1, true, true) && !a.staLoad.primed && !a.staLoad.heavy);
    }

    std::puts("PASS: AWDL STA-load gating (24/16 Mbps hysteresis, immediate heavy pause, StaLight wake/cancel/probe exit)");
}

int main() {
    testAwdlResidentServices();
    testAwdlAutoPause();
    testAwdlAirdropPinWaitAndWake();
    testAwdlIdleDemand();
    testAwdlShortProbeCycle();
    testAwdlStaLoadGating();
    testAwdlPendingPeers();
    testAwdlPeerRetry();
    test_awdl_tx_retry_ownership();
    testAwdlBusyPeer();
    testAwdlAddressAndPublication();
    testAwdlInterruptedSync();
    testAwdlReentrantDisable();
    testAwdlSyncPostSequence();
    testAwdlPeerAdmission();
    testAwdlPeerRestart();
    testAwdlNodeHandoff();
    testAwdlPresenceUnreachable();
    testAwdlNodeNotificationOrder();
    testAwdlReturningNode();
    testAwdlRotationFrequency();
    testAwdlRecoveryFrequency();
    test_vdev_guard_and_mac_country();
    test_action_frame_roundtrip_and_apple_sample();
    test_raw80211_ethernet_roundtrip();
    test_tsf_clock_and_wrap();
    test_election_and_lru_peer_table();
    testAwdlPeerActivityExpiry();
    testAwdlPeerActivityEviction(false);
    testAwdlPeerActivityEviction(true);
    testMissedSync();
    test_iouc_ring_and_core_ioctls();
    if (!testAwdlActionAdmission()) return 1;
    test_sui_preservation_and_sync_phase_and_rssi_guard();
    test_continuity_service_allowlist_and_priority();
    test_single_mac_mcc_vht80_guard();
    test_per_peer_cross_cluster_sync_phase();
    test_sparse_cold_peer_wake_and_non_sticky_recovery();
    test_finding5a_slot_guard_and_rc_reset_policy();
    std::printf("PASS: awdl_host_test (AP/RAW guard + PSF/MIF + SUI + 16TU Sync + per-peer cross-cluster phase + RSSI guard + RAW802.11<->Eth + TSF + LRU + IOUC ring + Core IOCTL + Continuity priority + MCC VHT80 guard + Finding 5A slot-end guard & RC reset policy ASan+UBSan) 100%% OK!\n");
    return 0;
}
