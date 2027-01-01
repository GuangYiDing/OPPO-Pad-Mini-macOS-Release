// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit test suite for OPPO Pad Mini (OPD2515) WCN7750 Wi-Fi.
//
// Compiles the EXACT production headers used by kernel.macho:
//   - board/opd2515/package/Opd2515WifiProto.h
//   - board/opd2515/package/Opd2515WifiDpProto.h
//   - board/opd2515/package/Opd2515Wpa2.h
//   - board/opd2515/package/Opd2515WifiScan.h
//
// Invoked automatically by scripts/preflight_audit.py (Gate C) with -Wall -Wextra -Werror
// and AddressSanitizer + UndefinedBehaviorSanitizer.

#include "Opd2515WifiDiagProto.h"
#include "Opd2515AwdlProto.h"
#include "Opd2515WifiAwdlReceipt.h"
#include "Opd2515Wifi.h"
#include "Opd2515WifiRecoveryProto.h"
#include "Opd2515WpssProto.h"
#include "Opd2515WifiDpProto.h"
#include "Opd2515WifiProto.h"
#include "Opd2515WifiFollow.h"
#include "Opd2515WifiAp.h"
#include "Opd2515WifiScan.h"
#include "Opd2515Wpa2.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <utility>

using namespace opd2515_wmi;
using namespace opd2515_dp;
using namespace opd2515_wpa2;
using namespace opd2515_a80211;

static bool hexEq(const uint8_t *got, const char *hex, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned v = 0;
        std::sscanf(hex + 2 * i, "%2x", &v);
        if (got[i] != uint8_t(v)) {
            std::fprintf(stderr, "hex mismatch at %zu: got %02x want %02x\n", i, got[i], v);
            return false;
        }
    }
    return true;
}

// Generic WMI TLV stream validator: walks every top-level TLV and returns exact list of (tag, len)
static std::vector<std::pair<uint16_t, uint16_t>> walkTlvs(const uint8_t *buf, uint32_t totalLen) {
    std::vector<std::pair<uint16_t, uint16_t>> out;
    uint32_t off = 0;
    while (off < totalLen) {
        assert(off + 4u <= totalLen);
        uint32_t hdr = opd2515_wmi::rdLe32(buf + off);
        uint16_t tag = uint16_t(hdr >> 16);
        uint16_t len = uint16_t(hdr & 0xffffu);
        off += 4u;
        assert((len & 3u) == 0u); // WMI TLVs are 4-byte aligned on wire
        assert(off + len <= totalLen);
        out.push_back({tag, len});
        off += len;
    }
    assert(off == totalLen);
    return out;
}

static void testTxDoorbell() {
    struct Ring { uint32_t hp, r2, shadowIdx; bool isDst; };
    Ring ring{24u, 0xc6000u, 12u, false};
    uint32_t offsets[2] = {}, count = 0;
    bool fault = true;
    auto write = [&](uint32_t off, uint32_t hp) {
        assert(count < 2u && hp == 0u);
        offsets[count++] = off;
        fault = true; // a later fault cannot turn a posted frame into a refund
        return true;
    };
    // A fault after descriptor preparation must leave the head unchanged.
    assert(!publishTxHead(ring, 0u, kDbDirect, fault, write));
    assert(ring.hp == 24u && count == 0u);
    fault = false;
    assert(publishTxHead(ring, 0u, kDbBoth, fault, write));
    assert(ring.hp == 0u && count == 2u && offsets[0] == 0xc6000u && offsets[1] == 0x534u);
    assert(!publishTxHead(ring, 8u, kDbDirect, fault, write));
    assert(ring.hp == 0u && count == 2u);

    // #166 blocks MMIO while asleep. Mode selection alone cannot commit HP.
    for (unsigned mask = 0u; mask < 4u; ++mask) {
        ring.hp = 24u;
        unsigned attempts = 0u;
        auto maybeWrite = [&](uint32_t off, uint32_t hp) {
            assert(ring.hp == 24u && hp == 0u);
            assert(off == (attempts == 0u ? 0xc6000u : 0x534u));
            return (mask & (1u << attempts++)) != 0u;
        };
        assert(publishTxHead(ring, 0u, kDbBoth, false, maybeWrite) == (mask != 0u));
        assert(attempts == 2u && ring.hp == (mask ? 0u : 24u));
    }

    // 1024 entries, one reserved. A BAR TP of 8 cannot override DMA TP 0:
    // admitting the wrap would let the next send publish HP == 8 as well.
    struct Tcl { uint32_t hp, esz, ringSizeWords; } tcl{8184u, 8u, 8192u};
    uint32_t next = tcl.hp;
    assert(!nextSourceHead(tcl, 0u, next) && next == 8184u);
    assert(!nextSourceHead(tcl, 0u, next) && next == 8184u);
    assert(nextSourceHead(tcl, 8u, next) && next == 0u);
    tcl.hp = next;
    assert(!nextSourceHead(tcl, 8u, next) && next == 0u);
    assert(nextSourceHead(tcl, 16u, next) && next == 8u);

    // WCN7750 REO_CMD uses 64 ten-word entries. The head and number move
    // together only on a real post, including the 16-bit command wrap.
    struct ReoRing { uint32_t hp, esz, ringSizeWords; } reo{630u, 10u, 640u};
    uint16_t number = 65535u;
    unsigned attempts = 0u;
    auto blocked = [&](uint32_t next, uint16_t seq) {
        ++attempts;
        assert(next == 0u && seq == 65535u);
        return false;
    };
    assert(!postReoCommand(reo, 0u, number, blocked) && !attempts);
    assert(!postReoCommand(reo, 20u, number, blocked) && attempts == 1u);
    assert(number == 65535u && reo.hp == 630u);
    auto post = [&](uint32_t next, uint16_t seq) {
        ++attempts;
        assert(next == (attempts == 2u ? 0u : 10u));
        assert(seq == (attempts == 2u ? 65535u : 1u));
        reo.hp = next;
        return true;
    };
    assert(postReoCommand(reo, 20u, number, post) && reo.hp == 0u);
    assert(postReoCommand(reo, 20u, number, post) && reo.hp == 10u && number == 2u);
    assert(!postReoCommand(reo, 20u, number, post) && attempts == 3u);

    for (uint32_t bad : {UINT32_MAX, 640u, 3u}) {
        assert(invalidDmaPointers(bad, 0, 640, 10) == RingDma);
        assert(invalidDmaPointers(0, bad, 640, 10) == RingSoftware);
    }

    // A shadow-only ring without a valid shadow has no publication path.
    ring = {4u, 0x106400u, 40u, false};
    count = 0;
    assert(!publishTxHead(ring, 0u, kDbShadow, false, write));
    assert(ring.hp == 4u && count == 0u);
    assert(publishTxHead(ring, 0u, kDbBoth, false, write));
    assert(ring.hp == 0u && count == 1u && offsets[0] == 0x106400u);
    ring.isDst = true;
    assert(issueDoorbell(ring, 0u, kDbDirect, write));
    assert(count == 2u && offsets[1] == 0x106404u);
}

// OPPO ffca9066, wmi_tlv_defs.h:6127-6143 and wmi_services.h:127,140,430,792-827.
static void testWmiPeerServices() {
    uint8_t ready[324] = {}, avail[32] = {};
    wrLe32(ready, 0x00200080);
    wrLe32(ready + 132, 0x00210038);
    wrLe32(ready + 192, 0x00100080);
    wrLe32(ready + 272, 8); // 79, low nibble of word 19
    wrLe32(ready + 288, 1); // 92, low nibble of word 23
    wrLe32(avail, 0x022f0014);
    wrLe32(avail + 4, 128);
    wrLe32(avail + 20, 0x400); // 234, word 3 of the 128..255 segment
    WmiPeerServices s{};
    auto check = [&](char c, char a, char d) {
        assert(s.create.value() == c && s.assoc.value() == a && s.syncDelete.value() == d);
    };
    check('?', '?', '?');
    for (unsigned n = 0; n < sizeof(ready); ++n) s.ready(ready, n);
    for (unsigned n = 0; n < 24; ++n) assert(!s.available(avail, n));
    check('?', '?', '?');
    assert(s.badReady == 132 && s.badReg == 60 && s.badMap == 132 && s.badAvailable == 24);
    assert(s.available(avail, 24));
    check('1', '?', '?');
    s.ready(ready, sizeof(ready));
    check('1', '1', '1');
    s = {};
    check('?', '?', '?');
    assert(!s.badReady && !s.badReg && !s.badMap && !s.badAvailable);
    for (unsigned off : {0u, 132u, 192u}) {
        ready[off + 2] ^= 1;
        s.ready(ready, sizeof(ready));
        ready[off + 2] ^= 1;
    }
    uint8_t shortPrefix[324] = {};
    wrLe32(shortPrefix, 0x00200004);
    memcpy(shortPrefix + 8, ready + 132, 192);
    s.ready(shortPrefix, 200);
    memcpy(shortPrefix, ready, 132);
    wrLe32(shortPrefix + 132, 0x00210004);
    memcpy(shortPrefix + 140, ready + 192, 132);
    s.ready(shortPrefix, 272);
    check('?', '?', '?');
    wrLe32(ready + 192, 0x0010005c); // would read word 23 from the next TLV
    wrLe32(ready + 288, 0x00100001);
    s.ready(ready, sizeof(ready));
    wrLe32(avail, 0x022e0014);
    assert(!s.available(avail, 24));
    wrLe32(avail, 0x022f0010); // adjacent data must not supply the last word
    assert(!s.available(avail, 24));
    wrLe32(avail, 0x022f0014);
    wrLe32(avail + 4, 256);
    assert(!s.available(avail, 24));
    assert(s.badReady == 2 && s.badReg == 2 && s.badMap == 2 && s.badAvailable == 2 && s.otherSegment == 1);
    check('?', '?', '?');
    wrLe32(ready + 192, 0x00100080);
    wrLe32(ready + 272, 0xfffffff7);
    wrLe32(ready + 288, 0xfffffffe);
    s.ready(ready, sizeof(ready));
    check('?', '0', '0');
    wrLe32(avail + 4, 128);
    wrLe32(avail + 20, 0xfffffbff);
    wrLe32(avail + 24, 0x00100004);
    wrLe32(avail + 28, 0x400);
    assert(s.available(avail, sizeof(avail)));
    check('0', '0', '0');
    wrLe32(ready + 272, 8);
    s.ready(ready, sizeof(ready));
    s.ready(ready, sizeof(ready)); // conflicting declarations stay unknown
    check('0', '?', '0');
}

// OPPO L1 ffca9066 wmi_unified.h:20423-20480,31845-31914 and
// wmi_tlv_defs.h:6369-6398,7178-7212. Header length excludes the TLV header.
static void testAwdlCommandReplies() {
    AwdlWmiWait w{};
    using Op = AwdlWmiWait::Op;
    {
        // Never count a retry or a late STOP as completion of DOWN.
        assert(!w.deferStop(100) && w.retryStopAt == 140);
        assert(!w.deferStop(140) && w.retryStopAt == 180);
        assert(!w.stopExpired(699) && w.stopExpired(700));
        assert(w.begin(Op::Stop));
        const uint8_t ack[8] = {4,0,0x29,0,1};
        assert(w.receive(kWmiEvtVdevStopped, ack, sizeof(ack)));
        assert(!w.stopExpired(700));  // consume the valid reply first
        w.clear();
        assert(w.stopExpired(701));
        w.stopped();
        assert(!w.stopExpired(9999) && !w.retryStopAt);
    }
    const uint8_t mac[6] = {2, 4, 6, 1, 3, 5};
    uint8_t buf[64]{};
    wrLe32(buf, 0x00280038);
    wrLe32(buf + 4, 1);
    wrLe32(buf + 8, 87); // No assumption that the firmware echoes zero.
    assert(w.handle(0x5001, nullptr, 0)); // a bad event cannot complete STA
    assert(w.handle(0x5001, buf, 60) && !w.done); // drained before posting
    buf[4] = 0;
    assert(!w.handle(0x5001, buf, 60)); // STA handles its own complete reply
    assert(w.handle(0x5001, buf, 12));
    buf[4] = 2;
    assert(w.handle(0x5001, buf, 60));
    buf[4] = 1;
    assert(w.begin(Op::Start));
    assert(!w.begin(Op::Stop));
    for (unsigned n = 0; n < 60; ++n) assert(!w.receive(0x5001, buf, n));
    wrLe32(buf, 0x00280008);
    assert(!w.receive(0x5001, buf, 60)); // trailing bytes cannot provide status
    wrLe32(buf, 0x00290038);
    assert(!w.receive(0x5001, buf, 60));
    wrLe32(buf, 0x00280038);
    buf[4] = 2;
    assert(!w.receive(0x5001, buf, 60));
    buf[4] = 1;
    buf[12] = 1;
    assert(!w.receive(0x5001, buf, 60)); // RESTART is not START
    buf[12] = 0;
    buf[16] = 4;
    assert(w.receive(0x5001, buf, 60));
    buf[16] = 0;
    assert(!w.receive(0x5001, buf, 60) && w.status == 4 && w.done);
    assert(!w.begin(Op::Start)); // until the worker has consumed it
    w.clear();
    assert(w.begin(Op::Start));
    wrLe32(buf, 0x00280010); // synthetic complete prefix through status
    assert(w.receive(0x5001, buf, 20) && !w.status);
    w.clear();
    assert(w.begin(Op::Stop));
    wrLe32(buf, 0x00280004);
    assert(!w.receive(0x5002, buf, 8));
    wrLe32(buf, 0x00290004);
    assert(!w.receive(0x5006, buf, 8));
    assert(!w.done && !w.begin(Op::Start)); // no reply yet, same reservation
    assert(w.receive(0x5002, buf, 8));
    w.clear();
    assert(w.begin(Op::Delete));
    wrLe32(buf, 0x01c20004);
    assert(w.receive(0x5006, buf, 8));
    struct Vector { Op op; uint32_t event, header; };
    const Vector peers[] = {
        {Op::BssCreate, 0x601a, 0x03640010}, {Op::PeerCreate, 0x601a, 0x03640010},
        {Op::PeerAssoc, 0x6006, 0x01b20010}, {Op::PeerDelete, 0x6007, 0x01c30010},
        {Op::BssDelete, 0x6007, 0x01c30010}
    };
    for (auto v : peers) {
        w.clear();
        wrLe32(buf, v.header);
        assert(!w.begin(v.op) && w.begin(v.op, mac));
        assert(!w.receive(v.event, buf, 20)); // unrelated BSS or peer
        memcpy(buf + 8, mac, 6);
        assert(!w.receive(0x601b, buf, 20));
        assert(!w.receive(v.event, buf, 19));
        assert(w.receive(v.event, buf, 20) && !w.status);
        memset(buf + 8, 0, 6);
    }
    w.clear();
    assert(w.begin(Op::PeerDelete, mac));
    memcpy(buf + 8, mac, 6);
    wrLe32(buf + 16, 1); // WMI_PEER_DELETE_REPLAY_FOR_UMAC
    assert(!w.receive(0x6007, buf, 20) && !w.done);
    wrLe32(buf + 16, 0);
    assert(!w.receive(0x6007, buf, 20) && !w.begin(Op::Start));
    w.clear();
    assert(w.begin(Op::BssDelete, mac));
    wrLe32(buf, 0x01c3000c); // declared prefix ends before optional replay_type
    assert(w.receive(0x6007, buf, 16));
    assert(w.badHeader && w.foreign && w.unexpected && w.replay);
}

static void testMgmtCompletionOwner() {
    using S = WmiFrameSlots;
    // A hotspot reports vdev 2 with bit 15 clear, exactly like STA descriptors.
    for (const auto owner : {S::Sta, S::Awdl, S::Ap}) {
        const unsigned expected = owner == S::Sta ? 0 : owner == S::Awdl ? 1 : 2;
        S pool;
        uint32_t seq = 1;
        for (unsigned i = 0; i < 2 * S::count; ++i) {
            uint32_t id;
            assert(pool.reserve(owner, seq, id));
            const bool retired = owner == S::Awdl && i % 2;
            if (retired) pool.retireAwdl();
            uint8_t tlv[48]{};
            wrLe32(tlv, 0x01a7002c);
            wrLe32(tlv + 4, id);
            const auto take = [&](uint32_t vdev) {
                wrLe32(tlv + 44, 8u | (vdev << 4));
                const auto r = parseWmiTxReports(0x7006, tlv, sizeof(tlv), 0);
                return r.count ? pool.release(rdLe32(r.ids), r.vdev).kind : S::Free;
            };
            for (uint32_t other : {0u, 1u, 2u, 3u})
                if (other != expected) assert(take(other) == S::Free && pool.used == 1);
            if (i == S::count) {
                wrLe32(tlv, 0x01a7000c); // old firmware has no explicit vdev
                const auto r = parseWmiTxReports(0x7006, tlv, 16, 0);
                assert(r.count && pool.release(rdLe32(r.ids), r.vdev).kind == owner && !pool.used);
            } else assert(take(expected) == (retired ? S::Retired : owner) && !pool.used);
        }
    }
}

static void testWmiFrameSlots() {
    using S = WmiFrameSlots;
    S mgmt, off;
    uint32_t seq = UINT32_MAX, id, first;
    assert(!mgmt.canReserve(S::Free) && !mgmt.canReserve(S::Retired));
    assert(mgmt.reserve(S::Awdl, seq, first, true) && first == 0xffffu && seq == 0u);
    for (unsigned i = 0; i < 30; ++i) assert(mgmt.reserve(S::Awdl, seq, id));
    assert(!mgmt.canReserve(S::Awdl) && mgmt.canReserve(S::Sta) && !mgmt.stalls);
    assert(!mgmt.reserve(S::Awdl, seq, id) && seq == 30u && mgmt.stalls == 1u);
    for (unsigned i = 0; i < 64; ++i) { // an ordered STA exchange retains admission
        assert(mgmt.reserve(S::Sta, seq, id) && !(id & 0x8000u) && mgmt.full());
        assert(!mgmt.canReserve(S::Sta) && !mgmt.reserve(S::Sta, seq, id));
        assert(mgmt.release(id).kind == S::Sta && !mgmt.full());
        assert(mgmt.blocked == S::Awdl); // The reserved STA slot cannot relieve AWDL.
    }
    assert(mgmt.release(first ^ 0x10000u).kind == S::Free);
    assert(mgmt.release(first).unicast && mgmt.release(first).kind == S::Free);
    assert(mgmt.canReserve(S::Awdl) && mgmt.reserve(S::Awdl, seq, id) && (id & 31u) == 31u && id != first);
    assert(mgmt.release(first).kind == S::Free);
    uint32_t sta;
    assert(mgmt.reserve(S::Sta, seq, sta));
    mgmt.retireAwdl();
    assert(mgmt.full() && mgmt.release(sta).kind == S::Sta);
    assert(mgmt.release(id).kind == S::Retired && mgmt.release(id).kind == S::Free);

    seq = 1u;
    assert(off.reserve(S::Offchan, seq, first) && first == 0x4021u);
    for (unsigned i = 0; i < 1024; ++i) {
        assert(off.reserve(S::Offchan, seq, id) && (id & 31u) != 1u);
        assert(off.release(id ^ 32u).kind == S::Free && off.release(id).kind == S::Offchan);
    }
    off.retireAwdl();
    assert(off.release(first).kind == S::Retired && !off.used);
    for (unsigned i = 0; i < S::count; ++i)
        assert(off.canReserve(S::Offchan) && off.reserve(S::Offchan, seq, id));
    assert(!off.canReserve(S::Offchan) && !off.reserve(S::Offchan, seq, id));

    // OPPO ffca9066 wmi_tlv_defs.h 6341–6360. Independent wire words.
    uint8_t b[180] = {};
    auto single = [&](uint32_t n) { return parseWmiTxReports(0x7006, b, n, 0).count; };
    wrLe32(b, 0x01a7002c); wrLe32(b + 4, 0x8001); wrLe32(b + 44, 0x18);
    for (uint32_t n = 0; n < 48; ++n) assert(!single(n));
    assert(single(48) == 1);
    for (unsigned st = 0; st <= 4; ++st) {
        wrLe32(b + 8, st);
        assert(single(48) == (st < 4u)); // COMPLETE_OK..COMPLETE_NO_ACK, then MAX
    }
    wrLe32(b + 8, 0);
    wrLe32(b + 48, 0x00120040); wrLe32(b + 52, 0x0329003c);
    wrLe32(b + 52 + 56, 8); // independent optional capture tx_status (SW abort)
    assert(single(116) == 1 && !single(112));
    wrLe32(b + 48, 0x00120044); wrLe32(b + 52, 0x03290040);
    assert(single(120) == 1 && !single(116));
    wrLe32(b + 52, 0x03280040); assert(!single(120));
    wrLe32(b + 44, 8); assert(!single(48)); // explicit vdev 0 on an AWDL descriptor
    wrLe32(b, 0x01a7000c); assert(single(16) == 1);
    wrLe32(b, 0x02820010); wrLe32(b + 4, 0x4021); assert(!single(20));
    assert(!parseWmiTxReports(0x7009, b, 16, 0).count);
    assert(parseWmiTxReports(0x7009, b, 20, 0).count == 1);
    wrLe32(b + 12, 4); assert(!parseWmiTxReports(0x7009, b, 20, 0).count);

    auto bundle = [&](uint32_t n) { return parseWmiTxReports(0x7007, b, n, 0).count; };
    memset(b, 0, sizeof(b));
    wrLe32(b, 0x02280004); wrLe32(b + 4, 2);
    wrLe32(b + 8, 0x00100008); wrLe32(b + 12, 0x8001); wrLe32(b + 16, 2);
    wrLe32(b + 20, 0x00100008); wrLe32(b + 28, 3);
    for (uint32_t n = 0; n < 32; ++n) assert(!bundle(n));
    assert(bundle(32) == 2);
    wrLe32(b + 4, 1); assert(bundle(32) == 1); // arrays can exceed num_reports
    wrLe32(b + 4, UINT32_MAX); assert(!bundle(32)); wrLe32(b + 4, 2);
    wrLe32(b + 20, 0x00100004); assert(!bundle(28)); wrLe32(b + 20, 0x00100008);
    // WMI_MGMT_TX_COMP_TYPE_MAX is not a completion. Keep its slot
    // pending, even when the other entry can return its own buffer.
    for (unsigned bad : {0u, 1u}) {
        wrLe32(b + 24, bad ? 0 : UINT32_MAX); wrLe32(b + 28, bad ? 4 : 3);
        assert(bundle(32) == 2 && !bundle(28));
        const auto reports = parseWmiTxReports(0x7007, b, 32, 0);
        assert(!reports.knownStatus(bad) && reports.knownStatus(1 - bad));
        assert(rdLe32(reports.ids + 4 * (1 - bad)) == (bad ? 0x8001u : 2u));
    }
    wrLe32(b + 28, 0);
    wrLe32(b + 32, 0x00100008); wrLe32(b + 44, 0x00100000);
    wrLe32(b + 48, 0x00120080); wrLe32(b + 52, 0x0329003c); wrLe32(b + 116, 0x0329003c);
    assert(bundle(sizeof(b)) == 2 && !bundle(sizeof(b) - 4));
    wrLe32(b + 116, 0x03290038); assert(!bundle(sizeof(b)));
    // The optional capture headers may grow together. OPPO ffca9066
    // wmi_tlv_helper.c uses the first element's declared stride.
    uint8_t expanded[188] = {};
    memcpy(expanded, b, 48);
    wrLe32(expanded + 48, 0x00120088);
    wrLe32(expanded + 52, 0x03290040);
    wrLe32(expanded + 120, 0x03290040);
    auto capture = [&](uint32_t n) { return parseWmiTxReports(0x7007, expanded, n, 0).count; };
    assert(capture(188) == 2 && !capture(184));
    wrLe32(expanded + 120, 0x0329003c); assert(!capture(188)); // mixed lengths
    wrLe32(expanded + 120, 0x03280040); assert(!capture(188)); // wrong second tag
    wrLe32(expanded + 52, 0x0329003e); assert(!capture(188)); // unaligned
    wrLe32(expanded + 52, 0x03290000); assert(!capture(188)); // undersized
    wrLe32(expanded + 52, 0x0329fffc); assert(!capture(188)); // declared overrun

    // OPPO ffca9066 wmi_tlv_helper.c:894-907,965-969 consumes the full
    // declared fixed TLV and reads the known prefix. Synthetic +4 extensions.
    memset(b, 0, sizeof(b));
    wrLe32(b, 0x01a70030); wrLe32(b + 4, 0x8001); wrLe32(b + 44, 0x18);
    wrLe32(b + 48, UINT32_MAX);
    assert(single(52) == 1 && !single(48) && !single(56));
    wrLe32(b + 52, 0x00120000); assert(single(56) == 1);
    wrLe32(b + 44, 8); assert(!single(52)); // still check the vdev
    wrLe32(b, 0x02820014); wrLe32(b + 4, 0x4021);
    auto offchan = [&](uint32_t n) { return parseWmiTxReports(0x7009, b, n, 1).count; };
    assert(offchan(24) == 1 && !offchan(20) && !offchan(28));
    wrLe32(b + 8, 4); assert(!offchan(24));
    wrLe32(b, 0x02280008); wrLe32(b + 4, 1); wrLe32(b + 8, UINT32_MAX);
    wrLe32(b + 12, 0x00100004); wrLe32(b + 16, 2);
    wrLe32(b + 20, 0x00100004); wrLe32(b + 24, 3);
    const auto ext = parseWmiTxReports(0x7007, b, 28, 0);
    assert(ext.count == 1 && rdLe32(ext.ids) == 2 && rdLe32(ext.status) == 3);
    assert(!bundle(24) && !bundle(32));
    wrLe32(b, 0x02280006); assert(!bundle(28));
    wrLe32(b, 0x02280000); assert(!bundle(28));
}

static void testWmiPreflightLengths() {
    // The size consulted before taking WMI scratch must match the actual encoding.
    uint8_t buf[2048] = {}, data[128] = {}, addr[6] = {2,1,2,3,4,5};
    uint32_t freqs[58] = {};
    HostMemChunk chunks[16] = {};
    PeerReoQueueParam queues[15] = {};
    for (unsigned n = 0; n <= 16; ++n)
        assert(buildWmiInitCmd(buf, sizeof(buf), nullptr, false, 2, 16, 2, chunks, n) == wmiInitLen(n));
    for (unsigned n = 1; n <= 58; ++n) {
        freqs[n-1] = 5220;
        assert(buildWmiScanChanListCmd(buf, sizeof(buf), freqs, n) == wmiChanListLen(n));
    }
    for (unsigned n = 1; n <= 15; ++n)
        assert(buildWmiPeerMultiReoSetupCmd(buf, sizeof(buf), 1, addr, queues, n) == wmiMultiReoLen(n));
    for (unsigned i = 0; i < 16; ++i) {
        const bool band5 = i & 1, ht = i & 2, he = i & 4, he160 = i & 8;
        assert(buildWmiPeerAssocCmd(buf, sizeof(buf), 0, addr, 1, 0, band5, true, ht, false, false, he, he160)
               == wmiPeerAssocLen(band5, ht, he, he160));
    }
    for (unsigned n = 1; n <= sizeof(data); ++n) {
        assert(buildWmiOffchanDataTxCmd(buf, sizeof(buf), 1, 1, 5220, 1, data, n) == wmiFrameLen(n, true));
        assert(buildWmiMgmtTxCmd(buf, sizeof(buf), 1, 1, 5220, 1, data, n) == wmiFrameLen(n, false));
    }
}

static void testStaStartReply() {
    AwdlWmiWait events{};
    // OPPO ffca9066 wmi_tlv_defs.h:6369, wmi_unified.h:20423-20480. START and
    // RESTART share the event. The requestor is not a sequence number.
    uint8_t start[60] = {56, 0, 0x28, 0, 0, 0, 0, 0, 87};
    assert(!events.handle(0x5001, start, sizeof(start)));
    start[12] = 1;
    assert(events.handle(0x5001, start, sizeof(start)));
    start[12] = 0;
    start[2] = 0x29;
    assert(events.handle(0x5001, start, sizeof(start)));
    start[2] = 0x28;
    for (uint8_t len : {12, 17, 60}) {
        start[0] = len;
        assert(events.handle(0x5001, start, sizeof(start)));
    }
    start[0] = 16;
    assert(!events.handle(0x5001, start, 20));

    // A full CE2 burst precedes the response in the last sleep. No
    // response at all must still terminate after at most one ring.
    for (bool arrives : {false, true}) {
        StaStartReply reply{};
        unsigned ms = 0, bursts = 0;
        auto drain = [&](unsigned n, bool) {
            if (ms < 1500) return 0u;
            ++bursts;
            assert(n == 16 && bursts <= 4);
            if (!arrives || bursts == 1) return n;
            reply.note(0);
            return 1u;
        };
        assert(reply.wait(64, drain, [&](unsigned n) { ms += n; }) == arrives);
        assert(ms == 1500 && bursts == (arrives ? 2u : 4u));
        assert(reply.accepted == arrives && !reply.rejected());
    }
    for (unsigned first : {0u, 4u}) {
        StaStartReply reply{};
        reply.note(first);
        assert(reply.rejected() == (first == 4));
        reply.note(first ? 0 : 4);
        assert(reply.accepted && reply.refusal == 4 && !reply.rejected());
    }

    // CSA Follow VDEV_RESTART uses resp_type=1, shares credits=2, and must arm StaClose on timeout.
    {
        uint8_t ev[60] = {56, 0, 0x28, 0, 0, 0, 0, 0, 87};
        // Normal START rejects type=1; Follow RESTART accepts type=1 and rejects stray type=0.
        AwdlWmiWait w{};
        ev[12] = 1;
        assert(w.handle(kWmiEvtVdevStartResp, ev, sizeof(ev), false));
        assert(!w.handle(kWmiEvtVdevStartResp, ev, sizeof(ev), true));
        ev[12] = 0;
        assert(w.handle(kWmiEvtVdevStartResp, ev, sizeof(ev), true));
        assert(!w.handle(kWmiEvtVdevStartResp, ev, sizeof(ev), false));
        assert(w.foreign == 2u);

        // End-to-end Follow::move through real AwdlWmiWait + StaStartReply + HtcWmiLimits(credits=2) + StaClose.
        auto runFollow = [](int mode) {
            // mode: 0 = RESTART ok (status=0), 1 = RESTART refused (status=4), 2 = RESTART timeout, 3 = param credit exhaustion
            AwdlWmiWait events{};
            StaStartReply staStart{};
            StaClose staClose{};
            WmiPeerServices svcs{};
            HtcWmiLimits htc{2u, 256u, 2048u};
            uint32_t credits = 2u;
            uint32_t drainedCredits = 0u;
            uint32_t sentCmds = 0u;
            bool peerOk = true;
            auto waitAndSend = [&](uint32_t cmdLen, bool allowDrain) -> bool {
                auto ch = htc.plan(cmdLen, 2048u, credits, false);
                if (ch.result == HtcTxResult::Blocked && allowDrain) {
                    assert(htc.giveBack(credits, htc.capacity - credits));
                    drainedCredits++;
                    ch = htc.plan(cmdLen, 2048u, credits, false);
                }
                if (!ch.publish(credits, [](bool) { return true; })) return false;
                sentCmds++;
                return true;
            };
            struct SimIo {
                AwdlWmiWait &events;
                StaStartReply &staStart;
                StaClose &staClose;
                WmiPeerServices &svcs;
                decltype(waitAndSend) &send;
                bool &peerOk;
                int mode;
                bool restart() {
                    if (!send(opd2515_follow::kRestartBytes, true)) return false;
                    staStart = {};
                    staStart.expectRestart = true;
                    return true;
                }
                int answer() {
                    auto drain = [&](uint32_t, bool) -> uint32_t {
                        if (mode == 2) return 0u;
                        uint8_t rsp[20] = {16, 0, 0x28, 0};
                        rsp[12] = 1u; // WMI_VDEV_RESTART_RESP_EVENT
                        rsp[16] = (mode == 1) ? 4u : 0u;
                        if (!events.handle(kWmiEvtVdevStartResp, rsp, sizeof(rsp), staStart.expectRestart)) {
                            staStart.note(rdLe32(rsp + 16));
                        }
                        return 1u;
                    };
                    uint32_t ms = 0u;
                    const bool got = staStart.wait(64u, drain, [&](uint32_t step) { ms += step; });
                    staStart.expectRestart = false;
                    if (!got) {
                        staClose.replyTimeout(kWmiCmdVdevRestart, svcs, 5000u);
                        return -1;
                    }
                    return staStart.accepted && !staStart.refusal ? 0 : 1;
                }
                void peer() {
                    if (!send(0x18u, true)) peerOk = false;
                    if (!send(0x18u, mode != 3)) peerOk = false;
                }
                bool up() {
                    if (!peerOk) return false;
                    return send(0x28u, true);
                }
            } io{events, staStart, staClose, svcs, waitAndSend, peerOk, mode};
            opd2515_follow::Follow f{};
            const auto out = f.move(io);
            assert(!staStart.expectRestart);
            assert(events.foreign == 0u);
            if (mode == 0) {
                assert(out == opd2515_follow::kMoved && sentCmds == 4u && drainedCredits >= 1u && staClose.command == 0u);
            } else if (mode == 1) {
                assert(out == opd2515_follow::kRefused && staStart.refusal == 4u && staClose.command == 0u);
            } else if (mode == 2) {
                assert(out == opd2515_follow::kNoAnswer && staClose.command == kWmiCmdVdevRestart && staClose.expired(5000u));
            } else {
                assert(out == opd2515_follow::kNotUp && !peerOk);
            }
        };
        for (int m = 0; m < 4; ++m) runFollow(m);

        // AWDL paused + directed wake during a 1500 ms follow move must not false-fail when compensated with expire(now, true).
        opd_awdl_watch::Receipt r{};
        constexpr uint64_t ms = 1000000ULL;
        assert(r.pause(1000u * ms, 1u, 5180u));
        assert(r.beginStop(1001u * ms, true));
        r.stopped(true, 1010u * ms);
        r.systemRequest(opd_awdl_watch::Receipt::Browse, 120u, 1100u * ms);
        assert(r.wakeBeforeScan());
        r.expire(2600u * ms, true); // follow waited 1500 ms
        assert(!r.wakeBlocked(2650u * ms));
        assert(r.view.state == opd_awdl_watch::Receipt::Paused);
    }
}

static void testStaCloseAndWait() {
    // OPPO ffca9066 wmi_tlv_defs.h:6384,7178 and wmi_unified.h:31845-31914.
    // handle returns false only when the event may complete a STA operation.
    AwdlWmiWait events{};
    uint8_t stop[8] = {4, 0, 0x29, 0};
    assert(!events.handle(0x5002, stop, sizeof(stop)));
    stop[2] = 0x28;
    assert(events.handle(0x5002, stop, sizeof(stop)));
    stop[2] = 0x29;
    stop[4] = 1;
    assert(events.handle(0x5002, stop, sizeof(stop)));
    uint8_t del[24] = {16, 0, 0xc3, 1, 0, 0, 0, 0, 2, 4, 6, 1, 3, 5};
    const uint8_t peer[6] = {2, 4, 6, 1, 3, 5};
    StaClose close{};
    auto rejected = [&](unsigned len) { return !close.peerDeleted(events, del, len, peer); };
    assert(!rejected(20) && rejected(16)); // declared 20, actual 16
    del[13] ^= 1;
    del[16] = 1;
    assert(rejected(20) && !close.deleteReplay); // replay belongs to another peer
    del[13] ^= 1;
    assert(rejected(20) && close.deleteReplay);
    del[16] = 0;
    assert(rejected(20)); // a replay was requested but never posted
    close = {};
    del[16] = 1;
    del[0] = 12;
    assert(!rejected(16) && !rejected(20)); // legacy prefix ends before replay_type
    for (uint8_t n : {4, 8, 13, 15}) {
        del[0] = n;
        assert(rejected(20));
    }
    del[16] = 0;
    del[0] = 20;
    assert(!rejected(24)); // known prefix in a longer structure
    del[2] = 0xc2;
    assert(rejected(24));
    del[2] = 0xc3;
    del[4] = 1;
    assert(events.begin(AwdlWmiWait::Op::PeerDelete, peer));
    assert(rejected(24) && events.done); // vdev 1 retains its original owner

    close = {};
    assert(!close.expired(0) && close.shouldDeauth(true, true));
    assert(!close.shouldDeauth(false, true) && !close.shouldDeauth(true, false));
    close.blocked(kWmiCmdVdevStop, 10);
    assert(!close.shouldDeauth(true, true) && !close.expired(609));
    close.blocked(kWmiCmdVdevDown, 200);
    close.blocked(kWmiCmdPeerDelete, 450);
    assert(!close.expired(609) && close.expired(610) && close.command == kWmiCmdPeerDelete);
    close = {};
    assert(close.shouldDeauth(true, true) && !close.expired(700));

    // wma_dev_if.c:2634-2644 waits for deletion only with service 92.
    WmiPeerServices services{};
    assert(!close.replyTimeout(kWmiCmdPeerDelete, services, 700)); // unknown
    services.syncDelete.note(false);
    assert(!close.replyTimeout(kWmiCmdPeerDelete, services, 700)); // legacy
    services.syncDelete.note(true);
    assert(!close.replyTimeout(kWmiCmdPeerDelete, services, 700)); // conflicting
    assert(!close.command && close.replyTimeout(kWmiCmdVdevStop, services, 700));
    assert(close.expired(700) && close.command == kWmiCmdVdevStop);
    close = {};
    close.blocked(kWmiCmdVdevDown, 700);
    services = {};
    services.syncDelete.note(true);
    assert(close.replyTimeout(kWmiCmdPeerDelete, services, 800));
    assert(close.expired(800) && close.command == kWmiCmdPeerDelete);

    // The capability governs a missing response only. A matching
    // WMI_PEER_DELETE_REPLAY_FOR_UMAC cannot complete this submission.
    for (unsigned flags : {0u, 1u, 2u, 3u}) {
        services = {};
        if (flags & 1) services.syncDelete.note(true);
        if (flags & 2) services.syncDelete.note(false);
        close = {};
        del[0] = 16;
        del[4] = 0;
        del[16] = 1;
        assert(rejected(20));
        del[16] = 0;
        assert(rejected(20));
        assert(close.replyTimeout(0x6002, services, 900) && close.expired(900));
        close = {};
        assert(close.replyTimeout(0x5003, services, 901));
        assert(close.command == 0x5003 && close.expired(901));
    }

    // The drain returned after the deadline. It may have delivered the
    // credit or cancelled the request. Never touch the ring after cancel.
    auto ready = [] { return true; };
    auto blocked = [] { return false; };
    assert(wmiWaitStep(true, 49, 50, blocked) == HtcTxResult::Blocked);
    assert(wmiWaitStep(true, 50, 50, blocked) == HtcTxResult::Invalid);
    assert(wmiWaitStep(true, 51, 50, ready) == HtcTxResult::Ready);
    assert(wmiWaitStep(false, 51, 50, [] { assert(false); return true; }) == HtcTxResult::Invalid);
}

static void testRxMgmtPending() {
    RxMgmtPending<2> pending{};
    MgmtRequest add{};
    add.generation = 5;
    add.peer[0] = 2;
    add.kind = MgmtRequest::Addba;
    add.tid = 4;
    add.token[0] = 7;
    assert(pending.push(add));
    pending.entries[pending.head].phase = MgmtRequest::Reply;
    assert(pending.push(add) && pending.count == 1);
    assert(pending.entries[pending.head].phase == MgmtRequest::Reply);
    MgmtRequest query = add;
    query.kind = MgmtRequest::Query;
    query.phase = MgmtRequest::Reply;
    assert(pending.push(query) && pending.push(query) && pending.count == 2);
    ++query.token[1];
    assert(!pending.push(query));
    add.kind = MgmtRequest::Delba;
    assert(pending.push(add) && pending.entries[pending.head].kind == MgmtRequest::Delba);
    pending.pop();
    assert(pending.push(query) && pending.entries[pending.head].token[1] == 0);
    pending.pop();
    assert(pending.entries[pending.head].token[1] == 1);
    auto other = query;
    other.vdevId = 1;
    assert(pending.push(other));
    pending.defer();
    assert(pending.entries[pending.head].vdevId == 1);
    pending.discard(0);
    assert(pending.count == 1 && pending.entries[pending.head].vdevId == 1);
    assert(pending.discard(1, other.peer) == 1);
    assert(!pending.count);
    // A pending reply for the previous binding must not cross a peer
    // deletion, even when the same radio and MAC are immediately reused.
    other.kind = MgmtRequest::Addba;
    other.phase = MgmtRequest::Reply;
    assert(pending.push(other) && pending.push(query));
    assert(pending.discard(1, other.peer) == 1);
    assert(!pending.discard(1, other.peer));
    assert(pending.count == 1 && pending.entries[pending.head].vdevId == 0);
    pending.pop();

    // Vdev 2 can reuse a MAC and TID after an AWDL handoff. Neither
    // a stale unmap nor a stalled AP bind may consume the other owner's reply.
    RxMgmtPending<4> shared{};
    auto ap = other;
    ap.vdevId = opd2515_ap::kVdevId;
    auto sta = other;
    sta.vdevId = 0;
    assert(shared.push(ap) && shared.push(other) && shared.push(sta) && shared.count == 3);
    auto htt = ap;
    htt.kind = MgmtRequest::Htt;
    assert(shared.push(htt) && shared.count == 3);
    assert(shared.entries[shared.head].kind == MgmtRequest::Addba);
    unsigned seen = 0;
    shared.step([&](MgmtRequest &r) {
        ++seen;
        return r.vdevId == 0;
    });
    assert(seen == 3 && shared.count == 2);
    assert(shared.discard(ap.vdevId, ap.peer) == 1 && shared.count == 1);
    assert(shared.entries[shared.head].vdevId == 1);
    assert(shared.push(ap) && shared.discard(1, other.peer) == 1);
    assert(shared.entries[shared.head].vdevId == ap.vdevId);
    assert(shared.discard(ap.vdevId) == 1 && !shared.count);

    // A busy AWDL REO ring is independent of STA management TX. A second
    // request for the same peer must not overtake the suspended agreement.
    const struct { MgmtRequest::Phase pause; const char *before, *after; } stages[] = {
        {MgmtRequest::Setup, "", "SRB3RB4"},
        {MgmtRequest::Bind, "R", "RSB3RB4"},
        {MgmtRequest::Reply, "RB", "RBS3RB4"},
    };
    for (const auto &stage : stages) {
        RxMgmtPending<3> q{};
        MgmtRequest first{};
        first.vdevId = 1;
        first.tid = 3;
        auto second = first;
        second.tid = 4;
        assert(q.push(first) && q.push(query) && q.push(second));
        std::string posted;
        unsigned visits = 0;
        bool holdSta = true, holdAwdl = true;
        auto advance = [&](MgmtRequest &r) {
            assert(++visits <= 3);
            bool busy = false;
            const auto blocked = [&](const MgmtRequest &req) {
                return req.vdevId == 1 ? holdAwdl && req.tid == 3 && req.phase == stage.pause : holdSta;
            };
            const bool sent = r.advance([&](MgmtRequest &req, bool &wait) {
                if (req.phase == MgmtRequest::Setup) {
                    if (blocked(req)) { wait = true; return false; }
                    posted += 'R';
                    req.phase = MgmtRequest::Bind;
                }
                if (blocked(req)) { wait = true; return false; }
                posted += 'B';
                return true;
            }, [&](MgmtRequest &req, bool &wait) {
                if (blocked(req)) { wait = true; return false; }
                posted += req.vdevId == 1 ? static_cast<char>('0' + req.tid) : 'S';
                return true;
            }, busy);
            assert(sent != busy);
            return sent;
        };
        q.step(advance);
        assert(visits == 2 && q.count == 3 && q.entries[q.head].tid == 3);
        assert(q.entries[q.head].phase == stage.pause && posted == stage.before);
        holdSta = false;
        visits = 0;
        q.step(advance);
        assert(visits == 2 && q.count == 2 && posted == std::string(stage.before) + "S");
        holdAwdl = false;
        visits = 0;
        q.step(advance);
        assert(visits == 2 && !q.count && posted == stage.after);
    }

    // Two independent ADDBAs take a bind and reply each. DELBA only
    // resets the queue. Credits can run out between any two submissions.
    for (unsigned initial : {0u, 1u, 2u}) {
        RxMgmtPending<3> work{};
        for (uint8_t tid : {2, 3, 5}) {
            MgmtRequest r{};
            r.tid = tid;
            r.kind = tid == 5 ? MgmtRequest::Delba : MgmtRequest::Addba;
            assert(work.push(r));
        }
        unsigned credits = initial;
        std::string sequence;
        auto post = [&](unsigned tid, bool &blocked) {
            if (!credits) { blocked = true; return false; }
            --credits;
            sequence += static_cast<char>('0' + tid);
            return true;
        };
        auto bind = [&](MgmtRequest &r, bool &blocked) { return post(r.tid, blocked); };
        auto reply = [&](MgmtRequest &r, bool &blocked) {
            assert(r.phase == MgmtRequest::Reply);
            return post(r.tid, blocked);
        };
        for (unsigned available = initial; available <= 5; ++available) {
            while (work.count) {
                bool blocked = false;
                const bool sent = work.entries[work.head].advance(bind, reply, blocked);
                if (blocked) { assert(!sent); break; }
                assert(sent);
                work.pop();
            }
            assert(sequence == std::string("22335", available));
            ++credits;
        }
        assert(!work.count);
    }
}

static void testHtcWireCredits() {
    // OPPO SM8845 ffca9066, fw-api/fw/htc.h HTC_FRAME_HDR, HTC_RECORD_HDR
    // and HTC_CREDIT_REPORT, htc_recv.c htc_process_trailer. Literal bytes,
    // including the non-WMI and reserved fields ignored by the stock parser.
    // HTC frame header, four bytes of HTT payload, then reports for EP2 and EP1.
    // Non-zero reserved bytes must never become additional credit entries.
    const uint8_t mixed[] = {2,2,16,0,12,0,0,0, 9,8,7,6,
                             1,8,1,9, 2,4,1,6, 1,2,1,5};
    HtcRx rx{};
    assert(decodeHtcFrame(mixed, sizeof(mixed), 9, 1, rx) == HtcRxError::Ok);
    assert(rx.dataLen == 4 && rx.wmiCredits == 2 && rx.otherReports == 1);
    for (unsigned n = 0; n < sizeof(mixed); ++n) {
        rx = {};
        assert(decodeHtcFrame(mixed, n, 9, 1, rx) != HtcRxError::Ok);
        assert(rx.wmiCredits == 0);
    }

    // These are trailer-only frames carried on EP0. Validate the entire trailer
    // before exposing any credit, including when a late record is incomplete.
    auto trailer = [&](std::initializer_list<uint8_t> tail, HtcRxError error, unsigned credits) {
        uint8_t wire[64] = {0,2};
        wire[2] = wire[4] = uint8_t(tail.size());
        std::memcpy(wire + 8, tail.begin(), tail.size());
        rx = {};
        assert(decodeHtcFrame(wire, 8 + tail.size(), 9, 1, rx) == error);
        assert(rx.dataLen == 0 && rx.wmiCredits == credits);
    };
    trailer({1,4,0,0, 1,2,0,0, 1,4,0,0, 1,3,0,0}, HtcRxError::Ok, 5);
    trailer({2,12,0,0, 0x55,0,0,0, 2,0,0x20,1, 0xaa,0,0,0, 1,4,0,0, 1,2,0,0}, HtcRxError::Ok, 2);
    trailer({3,8,0,0, 2,0,0x40,0, 2,0,0x20,1, 1,4,0,0, 1,2,0,0}, HtcRxError::Ok, 2);
    trailer({1,4,0,0, 1,2}, HtcRxError::Trailer, 0);
    trailer({1,4,0,0, 1,2,0,0, 1,4,0,0, 1,2}, HtcRxError::Trailer, 0);
    trailer({1,4,0,0, 1,2,0,0, 1,4}, HtcRxError::Trailer, 0);
    trailer({1,0,0,0}, HtcRxError::Credit, 0);
    trailer({1,5,0,0, 1,2,0,0,1}, HtcRxError::Credit, 0);
    trailer({1,4,0,0, 9,1,0,0}, HtcRxError::Endpoint, 0);
    uint8_t hdr[] = {0,2,4,0,0,0,0,0, 1,0,0,0};
    for (unsigned n : {0u, 3u, 5u}) {
        hdr[4] = uint8_t(n);
        assert(decodeHtcFrame(hdr, sizeof(hdr), 9, 1, rx) == HtcRxError::Trailer);
    }
    hdr[1] = 0; // Trailer length ignored unless the RX trailer bit is set.
    assert(decodeHtcFrame(hdr, sizeof(hdr), 9, 1, rx) == HtcRxError::Ok && rx.dataLen == 4);
    assert(decodeHtcFrame(mixed, sizeof(mixed), 2, 1, rx) == HtcRxError::Endpoint);

    // READY base and extended forms. Only the complete version 2.0 prefix
    // is required here. The extension carries no fields used by this driver.
    uint8_t ready[] = {1,0, 0x2c,1, 0x80,8, 9,0, 1,1,0,0};
    HtcReady info{};
    assert(decodeHtcReady(ready, 8, info));
    assert(!decodeHtcReady(ready, 7, info) && !decodeHtcReady(ready, 11, info));
    assert(decodeHtcReady(ready, 12, info));
    assert(info.count == 300 && info.unit == 2176 && info.allocation() == 255);
    ready[2] = ready[3] = 0;
    assert(!decodeHtcReady(ready, 12, info));
    ready[2] = 2;
    assert(decodeHtcReady(ready, 12, info) && info.allocation() == 2);
    ready[4] = ready[5] = 0;
    assert(!decodeHtcReady(ready, 12, info));
    uint8_t resp[] = {3,0, 0,1, 0,1, 0xb8,0x0d, 0,0,0,0};
    HtcService svc{};
    auto connect = [&](unsigned n, unsigned id, unsigned used) {
        return decodeHtcConnectResp(resp, n, id, 9, used, svc);
    };
    assert(connect(12, 0x100, 0) && svc.ep == 1 && svc.maxMsg == 3512);
    // Retain the existing complete eight-byte service prefix. A declared
    // full response short on the wire is rejected by decodeHtcFrame first.
    assert(connect(8, 0x100, 0) && !connect(7, 0x100, 0) && !connect(11, 0x100, 0));
    assert(!connect(12, 0x300, 0) && !connect(12, 0x100, 1));
    for (unsigned off : {4u, 5u, 8u}) {
        const auto saved = resp[off];
        resp[off] = 9;
        assert(!connect(12, 0x100, 0));
        resp[off] = saved;
    }
    resp[5] = 0;
    assert(!connect(12, 0x100, 0));
    resp[5] = 1;
    resp[6] = resp[7] = 0;
    assert(!connect(12, 0x100, 0));

    for (uint16_t id : {kHtcSvcWmiControl, kHtcSvcHttData}) {
        opd2515_wmi::wrLe16(resp + 2, id);
        opd2515_wmi::wrLe16(resp + 6, 3);
        assert(!connect(12, id, 0));
        opd2515_wmi::wrLe16(resp + 6, 4);
        assert(connect(12, id, 0) && svc.maxMsg == 4);
    }
    HtcWmiLimits small{1, 11, 4};
    assert(small.plan(0, 3520, 1, false).result == HtcTxResult::Invalid);
    assert(small.plan(0, 3520, 1, true).result == HtcTxResult::Ready);
    small.unit = 12;
    assert(small.plan(0, 3520, 1, false).result == HtcTxResult::Ready);

    // Historical ColorOS 17 startup fields, synthetic surrounding bytes.
    // No firmware-version switch. The .310 and .500 raw replies need HIL.
    uint8_t stockReady[] = {1,0, 2,0, 0x80,8, 5,0, 1,1,0,0};
    uint8_t stockWmi[]   = {3,0, 0,1, 0,1, 0xb8,0xd, 0,0,0,0};
    uint8_t stockHtt[]   = {3,0, 0,3, 0,2, 0xf8,7, 0,0,0,0};
    assert(decodeHtcReady(stockReady, sizeof(stockReady), info) && info.allocation() == 2);
    assert(decodeHtcConnectResp(stockWmi, sizeof(stockWmi), 0x100, info.maxEp, 0, svc));
    assert(svc.ep == 1 && svc.maxMsg == 3512);
    assert(decodeHtcConnectResp(stockHtt, sizeof(stockHtt), 0x300, info.maxEp, svc.ep, svc));
    assert(svc.ep == 2 && svc.maxMsg == 2040);

    // OPPO htc_send.c 1251-1304 and htc_services.c 344-349.
    // TLV excludes the 4-byte WMI header. The CE limit includes the 8-byte HTC header.
    HtcWmiLimits limits{2, 2176, 3512};
    auto plan = [&](uint32_t len, uint32_t avail) { return limits.plan(len, 3520, avail, false); };
    auto one = plan(2164, 1);
    assert(one.result == HtcTxResult::Ready && one.cost == 1 && one.needUpdate);
    assert(plan(2168, 1).result == HtcTxResult::Blocked && plan(0, 0).result == HtcTxResult::Blocked);
    assert(plan(2168, 2).cost == 2 && plan(3508, 2).result == HtcTxResult::Ready);
    assert(plan(3509, 2).result == HtcTxResult::Invalid && plan(UINT32_MAX, 2).result == HtcTxResult::Invalid);
    assert(limits.plan(3508, 3519, 2, false).result == HtcTxResult::Invalid);
    limits.capacity = 1;
    assert(plan(2168, 1).result == HtcTxResult::Invalid);
    limits.capacity = 4;
    assert(plan(0, 3).needUpdate && !plan(0, 4).needUpdate);
    auto noFlow = limits.plan(0, 3520, 0, true);
    assert(noFlow.result == HtcTxResult::Ready && !noFlow.needUpdate && !noFlow.cost);
    uint8_t tx[12] = {};
    assert(encodeHtcFrame(tx, 12, 1, resp, 4, one.needUpdate) == 12 && tx[1] == 1);
    uint32_t balance = 2;
    assert(!limits.giveBack(balance, 3) && balance == 2);
    assert(limits.giveBack(balance, 2) && balance == 4);
    // A CE failure cannot consume a credit. A successful publication is
    // final even when the device later reports failure. Two identical
    // returns can be distinct. Reject a third return with no debt.
    limits.capacity = balance = 2;
    unsigned attempts = 0;
    auto send = [&](uint32_t len, bool post) {
        return plan(len, balance).publish(balance, [&](bool update) {
            assert(update);
            ++attempts;
            return post;
        });
    };
    assert(!send(2168, false) && balance == 2 && attempts == 1);
    assert(send(2168, true) && balance == 0 && attempts == 2);
    assert(!send(0, true) && balance == 0 && attempts == 2);
    assert(limits.giveBack(balance, 1) && !send(2168, true) && attempts == 2);
    assert(limits.giveBack(balance, 1) && balance == 2);
    assert(!limits.giveBack(balance, 1) && balance == 2);
    assert(send(0, true) && balance == 1 && attempts == 3);
    assert(!send(UINT32_MAX, true) && balance == 1 && attempts == 3);
    assert(noFlow.publish(balance, [](bool update) { return !update; }) && balance == 1);

    // A pure EP0 return cannot complete a pending system suspend.
    uint8_t ctrl[] = {0,2,8,0,8,0,0,0, 1,4,0,0, 1,1,0,0};
    assert(decodeHtcFrame(ctrl, sizeof(ctrl), 5, 1, rx) == HtcRxError::Ok);
    assert(rx.wmiCredits == 1 && !rx.suspendReply(ctrl));
    ctrl[1] = 0;
    for (uint8_t id : {1, 3, 6, 7, 8}) {
        ctrl[8] = id;
        ctrl[9] = 0;
        assert(decodeHtcFrame(ctrl, sizeof(ctrl), 5, 1, rx) == HtcRxError::Ok);
        assert(rx.suspendReply(ctrl) == ((id == 6 || id == 7) ? id : 0));
    }
    limits.unit = 0;
    assert(plan(0, 1).result == HtcTxResult::Invalid);
    assert(!encodeHtcFrame(tx, 11, 1, resp, 4) && !encodeHtcFrame(tx, 12, 1, nullptr, 4));
}

static void testCeHtcWmiWire() {
    // 1. CE_SRC 16B & CE_DST 8B & MAX_BUFFER_LENGTH (0xb0)
    uint32_t ceSrc[4] = {};
    encodeCeSrcDesc(ceSrc, 0x1b0200000ULL, 3520u, 1u);
    assert(ceSrc[0] == 0xb0200000u);
    assert(ceSrc[1] == ((0x1u) | (3520u << 16)));
    assert(ceSrc[2] == 1u && ceSrc[3] == 0u);

    uint32_t ceDst[2] = {};
    encodeCeDstDesc(ceDst, 0x1b0180000ULL);
    assert(ceDst[0] == 0xb0180000u && ceDst[1] == 0x1u);
    assert(encodeCeDstMaxBufLen(0x12340080u, 3520u) == 0x12340dc0u);

    // 2. HTC connect + setup_complete_ex
    uint8_t htcBody[12] = {}, htcFrame[32] = {};
    assert(buildHtcConnectSvc(htcBody, kHtcSvcWmiControl, false, 2u) == 8u);
    assert(encodeHtcFrame(htcFrame, sizeof(htcFrame), 0u, htcBody, 8u) == 16u);
    assert(opd2515_wmi::rdLe32(htcFrame + 0u) == 0x00080000u);
    assert(opd2515_wmi::rdLe32(htcFrame + 8u) == 0x01000002u);
    assert(htcFrame[12] == 0x00u && htcFrame[13] == 2u);
    assert(buildHtcSetupCompleteEx(htcBody, false) == 12u);
    assert(opd2515_wmi::rdLe16(htcBody) == kHtcMsgSetupCompleteEx);

    // 2b. Verify WMI_VDEV_DELETE_RESP_EVENTID (wpss 0xc03e5bf0 & ko extract_vdev_delete_resp_tlv)
    static_assert(kWmiEvtVdevDeleteResp == 0x00005006u, "WMI_VDEV_DELETE_RESP_EVENTID must be 0x5006");

    // 3. WMI_INIT_CMDID (rx_decap_mode = 2 Ethernet)
    uint8_t buf[1024] = {};
    HostMemChunk ch = { 7u, 0xb0400000ULL, 4096u };
    uint32_t n = buildWmiInitCmd(buf, sizeof(buf), nullptr, false, 4u, 16u, 2u, &ch, 1u);
    assert(n == 0x184u + 20u);
    auto tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 3u);
    assert(tlvs[0] == std::make_pair(kTlvInitCmdFixed, uint16_t(0x1cu)));
    assert(tlvs[1] == std::make_pair(kTlvResourceConfig, uint16_t(0x15cu)));
    assert(tlvs[2] == std::make_pair(kTlvArrayStruc, uint16_t(20u)));
    assert(opd2515_wmi::rdLe32(buf + 0x058u) == 2u);          // [x28, #0x58] rx_decap_mode == ETHERNET
    assert(opd2515_wmi::rdLe32(buf + 0x094u) == 0x420u);      // num_msdu_desc = 1056
    assert(opd2515_wmi::rdLe32(buf + 0x09cu) == 1u);          // num_tdls_vdevs
    assert(opd2515_wmi::rdLe32(buf + 0x0ccu) == 2u);          // max_bssid_rx_filters = 2
    assert(opd2515_wmi::rdLe32(buf + 0x0d0u) == 0x00040600u); // [x28, #0xd0] flag1 stock (0x200|0x400|0x40000)
    assert(opd2515_wmi::rdLe32(buf + 0x0d4u) == 1u);          // [x28, #0xd4]
    assert(opd2515_wmi::rdLe32(buf + 0x110u) == 0x20u);       // cfg+0x10c = 32
    assert(opd2515_wmi::rdLe32(buf + 0x130u) == 0x00804020u); // [x28, #0x130] flag2 stock default
    assert(opd2515_wmi::rdLe32(buf + 0x134u) == 0x00104022u); // [x28, #0x134] flag3 stock default (no SMEM_MAILBOX)
    assert(opd2515_wmi::rdLe32(buf + 0x138u) == 0x00000010u); // [x28, #0x138] stock constant 16
    assert(opd2515_wmi::rdLe32(buf + 0x164u) == 4u);          // max_conc_cxns = 4
    assert(opd2515_wmi::rdLe32(buf + 0x168u) == 2u);          // sta_mlo_conn_max_num = 2
    // Regression guard: ensure no +0x20 sub-pointer offset bug corrupts [x28, #0xf0 / #0x150 / #0x158]
    assert(opd2515_wmi::rdLe32(buf + 0x0f0u) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0x150u) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0x158u) == 0u);

    // 4. WMI_SCAN_CHAN_LIST_CMDID (0x3003, pdev_id=0, flags=2, 28B per channel)
    const uint32_t freqs[3] = { 2412u, 2437u, 5180u };
    n = buildWmiScanChanListCmd(buf, sizeof(buf), freqs, 3u, 0u, false);
    assert(n == 0x14u + 3u * 28u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 2u);
    assert(tlvs[0] == std::make_pair(kTlvScanChanListFixed, uint16_t(0x0cu)));
    assert(tlvs[1] == std::make_pair(kTlvArrayStruc, uint16_t(84u)));
    assert(opd2515_wmi::rdLe32(buf + 0x04u) == 3u);
    assert(opd2515_wmi::rdLe32(buf + 0x08u) == 2u); // flags=COUNTRY_CHANGE
    assert(opd2515_wmi::rdLe32(buf + 0x0cu) == 0u); // pdev_id=0 (legacy convert!)
    assert(opd2515_wmi::rdLe32(buf + 0x14u) == 0x00500018u);
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 2412u);
    assert((opd2515_wmi::rdLe32(buf + 0x24u) & 0x3fu) == 1u); // 2.4G = 11G (1)
    assert(opd2515_wmi::rdLe32(buf + 0x14u + 56u + 4u) == 5180u);
    assert((opd2515_wmi::rdLe32(buf + 0x14u + 56u + 16u) & 0x3fu) == 0u); // 5G = 11A (0)

    // 5. WMI_VDEV_CREATE_CMDID (0x5001, 0x5c B incl. trailing MLO TLV2)
    const uint8_t mac[6] = { 0x02,0x25,0x15,0x77,0x50,0x01 };
    const uint8_t bssid[6] = { 0xaa,0xbb,0xcc,0xdd,0xee,0xff };
    n = buildWmiVdevCreateCmd(buf, sizeof(buf), 0u, mac, 0u);
    assert(n == 0x5cu);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 3u);
    assert(tlvs[0] == std::make_pair(kTlvVdevCreateFixed, uint16_t(0x30u)));
    assert(tlvs[1] == std::make_pair(kTlvArrayStruc, uint16_t(0x20u)));
    assert(tlvs[2] == std::make_pair(kTlvArrayStruc, uint16_t(0x00u)));
    assert(opd2515_wmi::rdLe32(buf + 0x1cu) == 0u); // pdev_id=0

    // 6. WMI_START_SCAN_CMDID (0x3001) — active (stock dwells) & passive (WMI_SCAN_FLAG_PASSIVE=0x8)
    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa001u, 0u, freqs, 3u, nullptr, 0u, false);
    assert(n == 0xccu + 3u * 4u + 8u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 9u);
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 60u);          // dwell_time_active
    assert(opd2515_wmi::rdLe32(buf + 0x1cu) == 110u);         // dwell_time_passive
    assert(opd2515_wmi::rdLe32(buf + 0x3cu) == 0x00000c2eu);  // BCAST|CCK|OFDM|FILTER|TPC|DS (bit0 PASSIVE=0)
    assert(opd2515_wmi::rdLe32(buf + 0x90u) == 80u);          // dwell_time_active_2g
    assert(opd2515_wmi::rdLe32(buf + 0xa0u) == 110u);         // dwell_time_passive_2g

    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa002u, 0u, freqs, 3u, nullptr, 0u, true);
    assert(n == 0xccu + 3u * 4u + 8u);
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 200u);
    assert(opd2515_wmi::rdLe32(buf + 0x1cu) == 200u);
    assert(opd2515_wmi::rdLe32(buf + 0x3cu) == 0x00000001u);  // WMI_SCAN_FLAG_PASSIVE (bit 0)
    assert(opd2515_wmi::rdLe32(buf + 0x54u) == 0u);           // n_probes = 0
    assert(opd2515_wmi::rdLe32(buf + 0x90u) == 200u);
    assert(opd2515_wmi::rdLe32(buf + 0xa0u) == 200u);

    // 6b. Connected-state broad active scan (stock seq 2224: >3 freqs -> dwell=40), targeted (<=3 -> dwell=110), & passive
    const uint32_t freqs4[4] = { 2412u, 2437u, 5180u, 5745u };
    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa003u, 0u, freqs4, 4u, nullptr, 0u, false, true);
    assert(n == 0xccu + 4u * 4u + 8u);
    assert(opd2515_wmi::rdLe32(buf + 0x10u) == 1u);           // scan_priority=1
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 40u);          // dwell_time_active=40 (broad connected)
    assert(opd2515_wmi::rdLe32(buf + 0x1cu) == 110u);         // dwell_time_passive=110
    assert(opd2515_wmi::rdLe32(buf + 0x20u) == 50u);          // min_rest=50
    assert(opd2515_wmi::rdLe32(buf + 0x24u) == 100u);         // max_rest=100
    assert(opd2515_wmi::rdLe32(buf + 0x30u) == 25u);          // idle_time=25
    assert(opd2515_wmi::rdLe32(buf + 0x34u) == 30000u);       // max_scan_time=30000
    assert(opd2515_wmi::rdLe32(buf + 0x3cu) == 0x00800c2eu);  // adaptive_dwell STATIC (bit 23) | flags
    assert(opd2515_wmi::rdLe32(buf + 0x90u) == 40u);          // dwell_time_active_2g=40
    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa005u, 0u, freqs, 3u, nullptr, 0u, false, true);
    assert(n == 0xccu + 3u * 4u + 8u);
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 110u && opd2515_wmi::rdLe32(buf + 0x90u) == 110u); // targeted <=3 freqs
    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa004u, 0u, freqs, 3u, nullptr, 0u, true, true);
    assert(opd2515_wmi::rdLe32(buf + 0x10u) == 2u && opd2515_wmi::rdLe32(buf + 0x18u) == 200u);
    assert(opd2515_wmi::rdLe32(buf + 0x3cu) == 0x00000001u);

    // 7. WMI_PEER_CREATE_CMDID (0x6001, 0x2c B incl. mandatory MLO TLV1)
    n = buildWmiPeerCreateCmd(buf, 0u, bssid, 0u);
    assert(n == 0x2cu);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 2u);
    assert(tlvs[0] == std::make_pair(kTlvPeerCreateFixed, uint16_t(0x1cu)));
    assert(tlvs[1] == std::make_pair(kTlvArrayStruc, uint16_t(0x08u)));
    assert(opd2515_wmi::rdLe32(buf + 0x24u) == 0x03d50004u);

    // 8. WMI_VDEV_START_REQUEST_CMDID (0x5003, 0xc0 B incl. wmi_channel + NoA + MLO + partner)
    n = buildWmiVdevStartCmd(buf, 0u, 5180u, 4u, reinterpret_cast<const uint8_t *>("TestAP"), 6u);
    assert(n == 0xc0u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 5u);
    assert(tlvs[0] == std::make_pair(kTlvVdevStartFixed, uint16_t(0x88u)));
    assert(tlvs[1] == std::make_pair(kTlvWmiChannel, uint16_t(0x18u)));
    assert(tlvs[2] == std::make_pair(kTlvArrayStruc, uint16_t(0u)));
    assert(tlvs[3] == std::make_pair(kTlvArrayStruc, uint16_t(0x0cu)));
    assert(tlvs[4] == std::make_pair(kTlvArrayStruc, uint16_t(0u)));
    assert(opd2515_wmi::rdLe32(buf + 0x4cu) == 2u && opd2515_wmi::rdLe32(buf + 0x50u) == 2u);
    assert(opd2515_wmi::rdLe32(buf + 0x64u) == 0u && opd2515_wmi::rdLe32(buf + 0x68u) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0x70u) == 0xffffffffu);
    assert(opd2515_wmi::rdLe32(buf + 0xb0u) == 0x03d60008u);
    assert(opd2515_wmi::rdLe32(buf + 0xb8u) == 0x0000000fu);

    // 9. WMI_MGMT_TX_SEND_CMDID (0x7008)
    uint8_t authFrm[30] = {};
    assert(buildAuthReqFrame(authFrm, sizeof(authFrm), mac, bssid, 1u) == 30u);
    n = buildWmiMgmtTxCmd(buf, sizeof(buf), 0u, 1u, 5180u, 0xb01f0000ULL, authFrm, 30u);
    assert(n == 0x3cu + 32u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 3u);
    assert(tlvs[0] == std::make_pair(kTlvMgmtTxSendFixed, uint16_t(0x28u)));
    assert(tlvs[1] == std::make_pair(kTlvArrayByte, uint16_t(32u)));
    assert(tlvs[2] == std::make_pair(kTlvTxSendParams, uint16_t(0x08u)));

    // 10. WMI_PEER_ASSOC_CMDID (0x6005, ALL 9 TLVs incl. 72B MLO peer assoc params!)
    n = buildWmiPeerAssocCmd(buf, sizeof(buf), 0u, bssid, 5u, 0x0431u, true, true, true);
    assert(n == 0x190u + 8u + 16u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 9u);
    assert(tlvs[0] == std::make_pair(kTlvPeerAssocFixed, uint16_t(0x114u)));
    assert(tlvs[3] == std::make_pair(kTlvVhtRateSet, uint16_t(0x14u)));
    assert(tlvs[5] == std::make_pair(kTlvArrayStruc, uint16_t(0x44u)));
    // WPA2-PSK must set NEED_PTK_4_WAY (0x4) | NEED_GTK_2_WAY (0x10) and NOT WMI_PEER_AUTH (0x1)
    uint32_t pf = opd2515_wmi::rdLe32(buf + 0x18u);
    assert((pf & (kPeerFlagNeedPtk4Way | kPeerFlagNeedGtk2Way)) == (kPeerFlagNeedPtk4Way | kPeerFlagNeedGtk2Way));
    assert((pf & kPeerFlagAuth) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0xacu) == 0x0bu && opd2515_wmi::rdLe32(buf + 0xb4u) == 0xffffffffu);

    // 10b. WMI_PEER_MULTI_RX_REORDER_QUEUE_SETUP_CMDID (0x6026, matching stock trace seq 738)
    PeerReoQueueParam reoP = { 16u, 0x00000000b0164000ULL, 16u, 1u, 1u };
    n = buildWmiPeerMultiReoSetupCmd(buf, sizeof(buf), 0u, bssid, &reoP, 1u);
    assert(n == 48u && opd2515_wmi::rdLe32(buf) == 0x04c5000cu && opd2515_wmi::rdLe32(buf + 0x14u) == 0x04c60018u);

    // 11. WMI_VDEV_UP (0x5005), INSTALL_KEY (0x5009), PEER_SET_PARAM (0x6004), DOWN/DEL/STOP
    assert(buildWmiVdevUpCmd(buf, 0u, 5u, bssid) == 0x28u);
    uint8_t tk[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    n = buildWmiVdevInstallKeyCmd(buf, sizeof(buf), 0u, bssid, 0u, kWmiKeyPairwise, kWmiCipherAesCcm, tk, 16u);
    assert(n == 0x7cu);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 2u);
    assert(opd2515_wmi::rdLe32(buf + 0x14u) == 0u); // WMI_KEY_PAIRWISE == 0
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 4u); // WMI_CIPHER_AES_CCM == 4
    // INSTALL_KEY_COMPLETE has a single fixed TLV. It echoes the command
    // identity, while the last word is the actual device status.
    for (uint32_t idx : {0u, 1u, 4u}) {
        const auto flags = idx ? kWmiKeyGroup : kWmiKeyPairwise;
        const auto cipher = idx == 4u ? kWmiCipherAesCmac : kWmiCipherAesCcm;
        assert(buildWmiVdevInstallKeyCmd(buf, sizeof(buf), 0, bssid, idx, flags, cipher, tk, 16) ==
               wmiInstallKeyTlvLen(16));
        uint8_t rsp[28] = {};
        wrLe32(rsp, 0x002a0018);
        memcpy(rsp + 4, buf + 4, 20);
        wrLe32(rsp + 24, 1);
        uint32_t st = 99;
        for (uint32_t n = 0; n < sizeof(rsp); ++n)
            assert(!matchStaInstallKey(rsp, n, bssid, idx, flags, st));
        for (uint32_t off : {0u, 2u, 4u, 8u, 13u, 16u, 20u}) {
            rsp[off] ^= 1;
            assert(!matchStaInstallKey(rsp, sizeof(rsp), bssid, idx, flags, st));
            rsp[off] ^= 1;
        }
        assert(st == 99 && matchStaInstallKey(rsp, sizeof(rsp), bssid, idx, flags, st) && st == 1);
        wrLe32(rsp + 24, 0);
        assert(matchStaInstallKey(rsp, sizeof(rsp), bssid, idx, flags, st) && !st);
        uint8_t extended[32] = {};
        memcpy(extended, rsp, sizeof(rsp));
        assert(!matchStaInstallKey(extended, 32, bssid, idx, flags, st)); // undeclared suffix
        wrLe32(extended, 0x002a001c);
        wrLe32(extended + 24, 7);
        assert(!matchStaInstallKey(extended, 28, bssid, idx, flags, st));
        assert(!matchStaInstallKey(extended, 32, bssid, idx + 1, flags, st));
        assert(!st && matchStaInstallKey(extended, 32, bssid, idx, flags, st) && st == 7);
        wrLe32(extended, 0x002a001a);
        assert(!matchStaInstallKey(extended, 30, bssid, idx, flags, st) && st == 7);
    }
    // Only an in-flight key operation may consume a reply. The next key
    // stays pending until the previous completion reports success.
    EapolWork keys{};
    EapolAction action{};
    action.installPtk = action.installGtk = action.installIgtk = true;
    keys.start(action, 7u, bssid, 100);
    assert(!keys.awaiting(100) && keys.gen == 7 && !memcmp(keys.peer, bssid, 6));
    for (unsigned elapsed : {79u, 81u, 499u, 500u}) {
        keys.sentM4(100);
        keys.pollM4(false, 99 + elapsed);
        assert(keys.phase == EapolWork::M4 && keys.deadline == 600);
        assert(keys.warnM4(99 + elapsed) == (elapsed > 80));
        if (elapsed > 80) assert(!keys.warnM4(100 + elapsed));
        keys.pollM4(elapsed != 500, 100 + elapsed);
        if (elapsed == 500) assert(keys.phase == EapolWork::Await && !keys.got && !keys.awaiting(600));
        else assert(keys.phase == EapolWork::Install && keys.deadline == 600 + elapsed);
    }
    // If the worker first polls after the deadline, WBM may already have
    // returned the slot. Only a still-outstanding M4 counts as a timeout.
    keys.sentM4(100);
    keys.pollM4(true, 601);
    assert(keys.phase == EapolWork::Install && keys.deadline == 1101);
    keys.posted(0, 0, 101);
    assert(keys.awaiting(600) && !keys.awaiting(601));
    keys.got = true;
    assert(!keys.awaiting(300));
    keys.installed(300);
    assert(!keys.action.installPtk && keys.action.installGtk && keys.action.installIgtk);
    keys.posted(1, 1, 302);
    keys.installed(305);
    assert(!keys.action.installGtk && keys.action.installIgtk && !keys.awaiting(305));
    assert(buildWmiPeerSetParamCmd(buf, 0u, bssid, kPeerParamAuthorize, 1u) == 0x18u);
    assert(opd2515_wmi::rdLe32(buf + 0x10u) == 0x03u && opd2515_wmi::rdLe32(buf + 0x14u) == 1u);
    assert(buildWmiVdevDownCmd(buf, 0u) == 8u);
    assert(buildWmiPeerDeleteCmd(buf, 0u, bssid) == 0x14u);
    assert(buildWmiVdevStopCmd(buf, 0u) == 0x0cu);
    assert(buildWmiPdevSetRegdomainCmd(buf, 0u, 0x30u, 0x30u, 0x30u, 0x10u, 0x10u) == 0xe0u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x005100dcu);
    assert(opd2515_wmi::rdLe32(buf + 0x08u) == 0x30u);
    assert(buildWmiPdevSetParamCmd(buf, 0u, 0x4cu, 0x1u) == 0x10u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x0052000cu);
    assert(opd2515_wmi::rdLe32(buf + 0x08u) == 0x4cu && opd2515_wmi::rdLe32(buf + 0x0cu) == 1u);
    assert(buildWmiPdevSetHwModeCmd(buf, 0u, 0u) == 0x10u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x0203000cu);
    assert(buildWmiSetCurrentCountryCmd(buf, 0u, "CN") == 0x0cu);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x025f0008u && buf[8] == 'C' && buf[9] == 'N');
    assert(buildWmiSetInitCountryCmd(buf, 0u, "CN") == 0x10u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x0287000cu && opd2515_wmi::rdLe32(buf + 0x08u) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0x0cu) == (uint32_t('C') | (uint32_t('N') << 8)));
    assert(buildWmiPdevSetAntennaModeCmd(buf, 0u, 2u, 2u) == 0x0cu);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x02050008u && opd2515_wmi::rdLe32(buf + 0x08u) == 0x00020002u);
    assert(buildWmiWowHostWakeupCmd(buf, false) == 0x08u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x00780004u && opd2515_wmi::rdLe32(buf + 0x04u) == 0u);
    assert(buildWmiPdevSetBaseMacaddrCmd(buf, 0u, mac) == 0x10u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x00ac000cu && opd2515_wmi::rdLe32(buf + 0x04u) == 0u);
    assert(buf[0x08u] == mac[0] && buf[0x0du] == mac[5]);
    assert(buildWmiCoexConfigCmd(buf, 0u, 1u, 35u, 44u, 1u) == 0x24u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x020a0020u && opd2515_wmi::rdLe32(buf + 0x08u) == 1u);
    assert(opd2515_wmi::rdLe32(buf + 0x0cu) == 35u && opd2515_wmi::rdLe32(buf + 0x10u) == 44u);
    // 11b. WMI_VDEV_TSF_TSTAMP_ACTION (0x5012) & WMI_VDEV_TSF_REPORT (0x5005)
    assert(buildWmiVdevTsfTstampActionCmd(buf, 1u, 4u) == 0x14u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x018a0010u);
    assert(opd2515_wmi::rdLe32(buf + 0x04u) == 1u && opd2515_wmi::rdLe32(buf + 0x08u) == 4u);
    uint8_t tsfEvt[0x3cu] = {};
    opd2515_wmi::wrLe32(tsfEvt + 0x00u, 0x018b0038u);
    opd2515_wmi::wrLe32(tsfEvt + 0x04u, 0u);
    opd2515_wmi::wrLe32(tsfEvt + 0x08u, 0x11223344u);
    opd2515_wmi::wrLe32(tsfEvt + 0x0cu, 0x00000005u);
    opd2515_wmi::wrLe32(tsfEvt + 0x10u, 0xaabbccddu);
    opd2515_wmi::wrLe32(tsfEvt + 0x14u, 0x00000009u);
    opd2515_wmi::wrLe32(tsfEvt + 0x18u, 1u);
    opd2515_wmi::wrLe32(tsfEvt + 0x1cu, 1u);
    opd2515_wmi::wrLe32(tsfEvt + 0x30u, 0x11223340u);
    opd2515_wmi::wrLe32(tsfEvt + 0x38u, 1u);
    auto tr = parseWmiVdevTsfReport(tsfEvt, sizeof(tsfEvt));
    assert(tr.valid && tr.vdevId == 0u && tr.tsfUs == 0x0000000511223344ULL);
    assert(tr.qtimer == 0x00000009aabbccddULL && tr.tsfId == 1u && tr.tsfIdValid == 1u);
    assert(tr.globalTsfLow == 0x11223340u && tr.hwValid == 1u);
    assert(!parseWmiVdevTsfReport(tsfEvt, 12u).valid);
    // 11c. IBSS VDEV_CREATE (OCB=6 rejected!), VDEV_RESTART (0xac B), RoC scan, OFFCHAN_DATA_TX (0x7009)
    assert(buildWmiVdevCreateCmd(buf, sizeof(buf), 1u, mac, 0u, 3u, 0u) == 0x5cu);
    assert(opd2515_wmi::rdLe32(buf + 0x08u) == 3u); // IBSS
    assert(buildWmiVdevCreateCmd(buf, sizeof(buf), 1u, mac, 0u, 6u, 0u) == 0u); // OCB(6) hard-rejected!
    assert(buildWmiVdevDeleteCmd(buf, 1u) == 8u && opd2515_wmi::rdLe32(buf) == 0x00570004u);
    assert(buildWmiVdevRestartCmd(buf, 1u, 5745u, 4u) == 0xacu);
    tlvs = walkTlvs(buf, 0xacu);
    assert(tlvs.size() == 3u); // Fixed + wmi_channel + NoA (NO MLO TLVs on RESTART!)
    n = buildWmiStartRocScanCmd(buf, sizeof(buf), 0xb001u, 1u, 2437u, 250u);
    assert(n > 0xccu && opd2515_wmi::rdLe32(buf + 0x1cu) == 250u && opd2515_wmi::rdLe32(buf + 0xa0u) == 250u &&
           opd2515_wmi::rdLe32(buf + 0x3cu) == 1u);
    assert(buildWmiStopScanCmd(buf, 0xb001u, 1u) == 0x18u && opd2515_wmi::rdLe32(buf) == 0x004e0014u);
    n = buildWmiOffchanDataTxCmd(buf, sizeof(buf), 1u, 7u, 5745u, 0xb01f0000ULL, authFrm, 30u);
    assert(n == 0x28u + 32u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 2u && tlvs[0] == std::make_pair(kTlvOffchanDataTxFixed, uint16_t(0x20u)));
    assert(kWmiEvtMgmtRx == 0x00007001u);
    assert(kWmiEvtMgmtSrngReap == 0x0000700eu);
    assert(kWmiEvtDiagDataContainer == 0x0001d00du);
    assert(kWmiEvtDiagEvent == 0x0001d011u);

    // 12. WMI_REG_CHAN_LIST_CC_EVENTID (0x3a001) & WMI_DIAG_DATA_CONTAINER_EVENTID (0x1d011) decoders
    memset(buf, 0, 128u);
    opd2515_wmi::wrLe32(buf + 0x00u, makeTlvHdr(0x025eu, 0x38u));
    opd2515_wmi::wrLe32(buf + 0x04u, 0u); // status OK
    opd2515_wmi::wrLe32(buf + 0x08u, 1u); // phyId
    buf[0x0cu] = 'C'; buf[0x0du] = 'N';
    opd2515_wmi::wrLe32(buf + 0x1cu, 1u); // dfsRegion
    opd2515_wmi::wrLe32(buf + 0x20u, 0x3au); // domainCode
    opd2515_wmi::wrLe32(buf + 0x34u, 2u); // num2gRules
    opd2515_wmi::wrLe32(buf + 0x38u, 5u); // num5gRules
    RegChanListCcSummary rc = parseRegChanListCcEvent(buf, 0x3cu);
    assert(rc.valid && rc.statusCode == 0u && rc.phyId == 1u);
    assert(rc.alpha2[0] == 'C' && rc.alpha2[1] == 'N');
    assert(rc.dfsRegion == 1u && rc.domainCode == 0x3au && rc.num2gRules == 2u && rc.num5gRules == 5u);

    // Its rules: what the tablet's firmware sent (console log of 2026-12-27: US, 144 bytes), and the same in the event with longer entries
    {
        const uint32_t sentRules[5][4] = { { 2402u, 2472u, 40u, 0u }, { 5170u, 5250u, 80u, 0u }, { 5250u, 5330u, 80u, 8u }, { 5490u, 5710u, 160u, 8u }, { 5735u, 5835u, 80u, 0u } };
        for (uint32_t size : { 16u, 20u }) {
            const uint32_t fixed = size == 16u ? 0x38u : 0x114u, first = 4u + fixed + 4u, whole = first + 6u * size;   // the sixth is for 6 GHz
            uint8_t ev[512] = {};
            opd2515_wmi::wrLe32(ev, makeTlvHdr(0x025eu, uint16_t(fixed)));
            opd2515_wmi::wrLe32(ev + 0x34u, 1u);
            opd2515_wmi::wrLe32(ev + 0x38u, 4u);
            opd2515_wmi::wrLe32(ev + 4u + fixed, makeTlvHdr(kTlvArrayStruc, uint16_t(6u * size)));
            for (uint32_t i = 0; i < 6u; ++i) {
                uint8_t *e = ev + first + i * size;
                opd2515_wmi::wrLe32(e, makeTlvHdr(0x025fu, uint16_t(size - 4u)));
                opd2515_wmi::wrLe32(e + 4u, i < 5u ? sentRules[i][0] | sentRules[i][1] << 16 : 5925u | 7125u << 16);
                opd2515_wmi::wrLe32(e + 8u, (i < 5u ? sentRules[i][2] : 320u) | 30u << 16 | 6u << 24);
                opd2515_wmi::wrLe32(e + 12u, i < 5u ? sentRules[i][3] : 0u);
            }
            const auto rules = [&](uint32_t len) { return parseRegRules(ev, len, parseRegChanListCcEvent(ev, len, size == 20u)); };
            const RegRules r = rules(whole);
            assert(r.count == 5u);
            for (uint32_t i = 0; i < 5u; ++i) {
                assert(r.rule[i].firstMhz == sentRules[i][0] && r.rule[i].lastMhz == sentRules[i][1] && r.rule[i].widestMhz == sentRules[i][2] && r.rule[i].conditions == sentRules[i][3]);
            }
            assert(r.mayBegin(5745u, 20u) && r.mayBegin(5775u, 80u) && r.mayBegin(5210u, 80u) && !r.mayBegin(5290u, 80u) && !r.mayBegin(5260u, 20u) && !r.mayBegin(6115u, 20u));
            assert(r.mayBegin(2412u, 20u) && !r.mayBegin(2467u, 20u) && !r.mayBegin(5210u, 160u) && !r.mayBegin(0u, 20u) && !RegRules{}.mayBegin(5745u, 20u));
            for (uint32_t len = 0; len < whole; ++len) {   // cut off: all the rules it is about, or none
                std::vector<uint8_t> part(ev, ev + len);
                assert(parseRegRules(part.data(), len, parseRegChanListCcEvent(part.data(), len, size == 20u)).count == (len >= first + 5u * size ? 5u : 0u));
            }
            opd2515_wmi::wrLe32(ev + 0x38u, 0xffffffffu);
            assert(rules(whole).count == 0u);
            opd2515_wmi::wrLe32(ev + 0x38u, 4u);
            opd2515_wmi::wrLe32(ev + 4u, 1u);              // the firmware could not do it
            assert(rules(whole).count == 0u);
        }
    }

    memset(buf, 0, 64u);
    opd2515_wmi::wrLe32(buf + 0x00u, makeTlvHdr(kTlvArrayByte, 20u));
    opd2515_wmi::wrLe32(buf + 0x04u, (8u << 16) | 0x01u); // type=1, plen=8
    opd2515_wmi::wrLe32(buf + 0x08u, 0x11223344u);
    opd2515_wmi::wrLe32(buf + 0x0cu, 0x55667788u);
    buf[0x10u] = 0xabu;
    uint32_t diagCur = 0u;
    WmiDiagEntry de = {};
    assert(parseWmiDiagContainerNext(buf, 24u, diagCur, &de));
    assert(de.type == 1u && de.payloadLen == 8u && de.meta0 == 0x11223344u && de.payload[0] == 0xabu && diagCur == 20u);
    assert(!parseWmiDiagContainerNext(buf, 24u, diagCur, &de));

    // VHT80 center frequency + VDEV_START (stock seq 736) + cleartext AWDL PEER_ASSOC VHT80 (stock seq 954)
    assert(vht80CenterFreqMhz(5745u) == 5775u);
    assert(vht80CenterFreqMhz(5220u) == 5210u);
    assert(vht80CenterFreqMhz(2437u) == 0u);
    uint8_t vs80[0xc0] = {};
    assert(buildWmiVdevStartCmd(vs80, 1u, 5745u, kWmiPhyMode11acVht80, nullptr, 0u, 100u, 0u, 5775u) == 0xc0u);
    assert(opd2515_wmi::rdLe32(vs80 + 0x90u) == 5745u);
    assert(opd2515_wmi::rdLe32(vs80 + 0x94u) == 5775u);
    assert((opd2515_wmi::rdLe32(vs80 + 0x9cu) & 0x3fu) == kWmiPhyMode11acVht80);
    uint8_t pa80[512] = {};
    const uint8_t peerMac[6] = { 0x26, 0xd8, 0x41, 0x39, 0x58, 0xbe };
    uint32_t paLen = buildWmiPeerAssocCmd(pa80, sizeof(pa80), 1u, peerMac, 1u, 0x0421u, true, false, true, true);
    assert(paLen == 424u);
    assert(opd2515_wmi::rdLe32(pa80 + 0x18u) == 0x0621b003u); // AUTH|QOS|HT|40M|LDPC|DYN_MIMOPS|VHT|VHT_EXT|80M (no WPA2!)
    assert(opd2515_wmi::rdLe32(pa80 + 0x24u) == 0x000001efu);
    assert(opd2515_wmi::rdLe32(pa80 + 0x38u) == 0x31c001b0u);
    assert(opd2515_wmi::rdLe32(pa80 + 0x3cu) == kWmiPhyMode11acVht80);
    uint32_t vhtOff = 0x118u + 4u + 8u + 4u + 16u;
    assert(opd2515_wmi::rdLe32(pa80 + vhtOff + 0x04u) == 0x030cu);
    assert(opd2515_wmi::rdLe32(pa80 + vhtOff + 0x08u) == 0xfffau);
    assert(opd2515_wmi::rdLe32(pa80 + vhtOff + 0x0cu) == 0x030cu);
    assert(opd2515_wmi::rdLe32(pa80 + vhtOff + 0x10u) == 0xfffau);
}

// A ring filled by a chip whose register runs ahead of the entries, and whose copy of the head in memory comes after them. Each entry
// carries its number, so that a second reading, a skipped entry and one that was not written yet all show.
struct RingChip {
    static constexpr uint32_t kEntries = 64u, kStride = 8u, kWords = kEntries * kStride;
    uint64_t entry[kEntries] = {};
    uint64_t counted = 0u, written = 0u, copied = 0u;   // by the register, in the ring, by the copy
    uint64_t taken = 0u, wrong = 0u, asked = 0u;
    uint32_t tail = 0u;
    RingHead head = {};

    void write() { for (; written < counted; ++written) entry[written % kEntries] = written + 1u; }
    void comes(uint32_t n) { counted += n; write(); }
    static uint32_t at(uint64_t n) { return static_cast<uint32_t>(n % kEntries) * kStride; }
    void take(uint32_t h, uint32_t most) {
        for (uint32_t n = 0u; tail != h && n < most; ++n) {
            if (entry[tail / kStride] != taken + 1u) wrong++;
            taken++;
            tail = (tail + kStride) % kWords;
        }
    }
    void look(uint64_t nowMs, uint32_t most = 256u) {
        const RingLook l = head.look(at(copied), tail, kWords, kStride, nowMs, [this] { asked++; return at(counted); });
        assert(l.src == RingValid);
        take(l.head, most);
    }
    void lookAsBefore(uint32_t most = 256u) { take(at(copied) != tail ? at(copied) : at(counted), most); }
    bool allRight() const { return wrong == 0u && taken == counted; }
};

static void runRing(RingChip &c, bool before, uint32_t seed, uint32_t steps) {
    uint32_t x = seed;
    const auto dice = [&](uint32_t n) { x = x * 1103515245u + 12345u; return (x >> 16) % n; };
    const auto look = [&](uint64_t ms) { if (before) c.lookAsBefore(16u); else c.look(ms, 16u); };
    for (uint32_t i = 0u; i < steps; ++i) {
        if (dice(2) == 0u) {
            const uint64_t read = c.taken < c.counted ? c.taken : c.counted;
            for (uint32_t n = dice(6); n != 0u && c.counted - read < RingChip::kEntries - 1u; --n) c.counted++;
        }
        if (dice(2) == 0u) c.write();
        if (dice(2) == 0u) c.copied = c.written;
        look(1000u + i / 8u);
    }
    c.write();
    c.copied = c.written;
    for (uint32_t i = 0u; i < 2u * RingChip::kEntries; ++i) look(5000u + steps + i);
}

static void testRingHead() {
    for (uint32_t seed = 1u; seed <= 50u; ++seed) {
        RingChip now;   // no entry is taken twice or left out
        runRing(now, false, seed, 4000u);
        assert(now.allRight() && now.counted > 3000u && now.head.late != 0u && now.head.rescues == 0u);
        RingChip was;
        runRing(was, true, seed, 4000u);
        assert(was.wrong != 0u && was.taken > was.counted && (was.taken - was.counted) % RingChip::kEntries == 0u);
    }
    {   // As it was, step by step: the register is believed, the copy is still the old one, 63 finished entries are read again
        RingChip c;
        c.comes(10u);
        c.copied = 10u;
        c.lookAsBefore();
        c.comes(1u);
        c.lookAsBefore();
        assert(c.taken == 11u && c.wrong == 0u);
        c.lookAsBefore();
        assert(c.taken == 11u + 63u && c.wrong != 0u);
        // Now, in the same place: the entry waits for the copy
        RingChip n;
        n.comes(10u);
        n.copied = 10u;
        n.look(100u);
        n.comes(1u);
        n.look(101u);
        n.look(102u);
        assert(n.taken == 10u && n.head.late == 1u);
        n.copied = 11u;
        n.look(103u);
        assert(n.allRight());
    }
    {   // The copy never moves: after 20 ms the register helps out, and the standing copy is not taken for a new head
        RingChip c;
        c.comes(5u);
        c.look(100u);
        c.look(119u);
        assert(c.taken == 0u);
        c.look(120u);
        assert(c.allRight() && c.head.rescues == 1u);
        c.look(121u);
        c.look(300u);
        assert(c.taken == 5u);
        c.comes(3u);
        c.look(301u);
        c.look(320u);
        assert(c.taken == 5u);
        c.look(321u);
        assert(c.allRight() && c.head.rescues == 2u);
        c.look(321u);   // the copy still stands where it stood before the first time
        assert(c.taken == 8u);
        // It moves again, to a place behind the tail first, then past it
        c.copied = 7u;
        c.look(322u);
        assert(c.taken == 8u);
        c.comes(1u);
        c.copied = 9u;
        c.look(323u);
        assert(c.allRight() && c.head.ahead == 0u);
    }
    {   // A copy that never moves, an entry every other millisecond, written one millisecond after the register: none is read too early
        RingChip c;
        for (uint64_t t = 1000u; t < 3000u; ++t) {
            c.write();
            if (t % 2u == 0u) c.counted++;
            c.look(t);
        }
        assert(c.wrong == 0u && c.taken > 950u && c.head.rescues > 50u);
    }
    {   // What the register was believed for is read in portions without another wait
        RingChip c;
        c.comes(40u);
        uint64_t t = 1000u;
        for (; c.taken != 40u && t < 2000u; ++t) c.look(t, 1u);
        assert(c.allRight() && t == 1000u + 20u + 40u && c.head.rescues == 1u && c.asked == 21u);
        // The copy catches up in the middle of the next ones
        c.comes(20u);
        for (; c.taken != 45u && t < 2000u; ++t) c.look(t, 1u);
        c.copied = 45u;
        c.look(++t, 1u);
        c.copied = 60u;
        for (uint32_t n = 0u; n < 15u; ++n) c.look(++t, 1u);
        assert(c.allRight() && c.head.ahead == 0u);
    }
    {   // The copy follows a part of the way and stands again, for several laps
        RingChip c;
        uint64_t t = 1000u;
        c.comes(5u);
        for (; c.taken != 5u; ++t) c.look(t);
        c.copied = 3u;
        c.look(++t);
        for (uint32_t n = 0u; n < 200u; ++n, t += 100u) {
            c.comes(1u);
            for (uint32_t k = 0u; k < 90u; ++k) c.look(t + k);
            assert(c.allRight());
        }
    }
    {   // A copy that moves, however slowly, gets its 20 ms again each time
        RingChip c;
        uint64_t t = 1000u;
        c.comes(40u);
        for (; c.taken != 40u; ++t) c.look(t);
        c.comes(1u);
        for (; c.copied != 41u; ++c.copied) for (uint32_t k = 0u; k < 15u; ++k) c.look(++t);
        c.look(++t);
        assert(c.allRight() && c.head.rescues == 1u && c.head.ahead == 0u);
    }
    {   // Caught up once: a copy at an old place is a new lap. Also when the old stretch goes over the end of the ring
        RingChip c;
        uint64_t t = 1000u;
        c.comes(60u);
        c.copied = 60u;
        c.look(t);
        c.comes(10u);
        for (; c.taken != 70u; ++t) c.look(t);
        for (uint32_t k = 0u; k < 60u; ++k) c.look(++t);
        c.copied = 63u;
        c.look(++t);
        c.copied = 66u;
        c.look(++t);
        assert(c.allRight() && c.head.ahead != 0u);
        c.copied = 70u;
        c.look(++t);
        assert(c.allRight() && c.head.ahead == 0u);
        c.comes(60u);
        c.copied = 128u;
        c.look(++t);
        assert(c.taken == 128u && c.wrong == 0u);
    }
    {   // The register was believed for more than a whole ring; the copy then follows to a place of the lap before
        RingChip c;
        uint64_t t = 1000u;
        for (; c.taken < 72u; ++t) {
            if (c.taken == c.counted) c.comes(c.taken < 64u ? 16u : 8u);
            c.look(t);
        }
        for (uint32_t at : {56u, 60u, 63u, 64u, 71u}) {
            c.copied = at;
            for (uint32_t k = 0u; k < 60u; ++k) c.look(++t);
            assert(c.allRight());
        }
        c.copied = 72u;
        c.look(++t);
        const uint32_t helped = c.head.rescues;
        c.comes(5u);
        c.copied = 77u;
        c.look(++t);   // caught up: the copy decides again, at once
        assert(c.allRight() && c.head.rescues == helped);
    }
    {   // The tail comes by the copy's place in the middle of a portion: the rest needs no other wait
        RingChip c;
        uint64_t t = 1000u;
        c.comes(40u);
        for (; c.taken != 40u; ++t) c.look(t);
        c.comes(40u);
        for (; c.taken == 40u; ++t) c.look(t, 8u);
        const uint64_t began = t;
        for (; c.taken != 80u; ++t) c.look(t, 8u);
        assert(c.allRight() && t - began == 4u && c.head.rescues == 2u);
    }
    for (uint32_t lead = 1u; lead < 200u; ++lead) {   // it stands at 0, the tail goes any way ahead, and it follows in steps of 1 to 13
        RingChip c;
        uint64_t t = 1000u;
        while (c.taken < lead) {
            if (c.taken == c.counted) c.comes(lead - c.taken < 30u ? static_cast<uint32_t>(lead - c.taken) : 30u);
            c.look(++t);
        }
        for (uint32_t at = 1u + lead % 7u; at < lead; at += 1u + (at * 5u + lead) % 13u) {
            c.copied = at;
            for (uint32_t k = 0u; k < 25u; ++k) c.look(++t);
            assert(c.allRight());
        }
        c.copied = lead;
        c.look(++t);
        c.comes(3u);
        c.copied += 3u;
        c.look(++t);
        assert(c.allRight() && t < 1000000u);
    }
    // The copy stood until the tail was more than a ring ahead, and is there again at once. Its step then looks like a short one
    const auto stood = [](RingChip &c, uint64_t &t, uint32_t lead) {
        while (c.taken < lead) {
            if (c.taken == c.counted) c.comes(lead - c.taken < 30u ? static_cast<uint32_t>(lead - c.taken) : 30u);
            c.look(++t);
        }
    };
    for (uint32_t lead : {70u, 130u, 200u, 1000u}) for (uint32_t gap : {1u, 5u, 10u, 16u, 19u, 40u}) {   // an entry every `gap` ms, no pause
        RingChip c;
        uint64_t t = 1000u, slow = 0u, longest = 0u;
        stood(c, t, lead);
        c.copied = c.written;
        c.look(++t);
        for (uint32_t n = 0u; n < 500u; ++n) {
            c.comes(1u);
            c.copied = c.written;
            uint64_t wait = 0u;
            for (uint32_t k = 0u; k < gap; ++k) { c.look(++t); wait += c.taken != c.counted; }
            assert(c.wrong == 0u);
            slow += wait != 0u;
            if (wait > longest) longest = wait;
        }
        assert(c.taken == c.counted && slow <= 1u && longest <= 20u);
    }
    for (uint32_t every : {2u, 3u}) {   // the same, and the copy goes on being 25 ms late now and then: no longer than that
        RingChip c;
        uint64_t t = 1000u;
        uint32_t slow = 0u;
        stood(c, t, 72u);
        c.copied = c.written;
        c.look(++t);
        for (uint32_t n = 0u; n < 300u; ++n) {
            c.comes(1u + n % 7u);
            const uint32_t late = n % every == 0u ? 25u : 0u;
            uint32_t wait = 0u;
            for (uint32_t k = 0u; k < 100u; ++k) {
                if (k >= late) c.copied = c.written;
                c.look(++t);
                if (c.taken != c.counted) wait = k + 1u;
            }
            assert(c.allRight());
            slow += wait > late;
        }
        assert(slow == 0u);
    }
    {   // It follows a part of the way again and again while entries come, stands elsewhere than the register, and is more than a ring behind
        RingChip c;
        uint64_t t = 1000u;
        stood(c, t, 100u);
        for (uint32_t n = 1u; n <= 12u; ++n) {
            c.copied += 2u;
            c.comes(3u);
            for (uint32_t k = 0u; k < 60u; ++k) c.look(++t);
            assert(c.allRight());
        }
        // Whole rings behind once and twice: that is not enough to be taken for caught up
        for (uint32_t n = 0u; n < 2u; ++n) {
            c.comes(1u);
            c.copied = c.counted - RingChip::kEntries;
            for (uint32_t k = 0u; k < (n == 0u ? 60u : 2u); ++k) c.look(++t);
            assert(c.wrong == 0u && c.head.ahead == RingChip::kWords - (n == 0u ? 0u : RingChip::kStride));
        }
        // It comes all the way in one step before the third time: the count begins anew with the next time it stands
        c.comes(RingChip::kEntries - 2u);
        c.copied += RingChip::kEntries - 1u;
        c.look(++t);
        c.copied = c.counted;
        c.look(++t);
        c.look(++t);
        assert(c.allRight() && c.head.ahead == 0u);
        stood(c, t, static_cast<uint32_t>(c.taken) + 70u);
        c.comes(1u);
        c.copied = c.counted - RingChip::kEntries;
        for (uint32_t k = 0u; k < 60u; ++k) c.look(++t);
        assert(c.allRight() && c.head.ahead == RingChip::kWords);
        c.comes(RingChip::kEntries / 8u + 2u);
        c.copied += 1u;
        for (uint32_t k = 0u; k < 60u; ++k) c.look(++t);
        assert(c.allRight() && c.head.agreed == 0u && c.head.ahead != 0u);
    }
    {   // Back at once, and then so much traffic that the register is often a few entries ahead while it is read
        RingChip c;
        uint64_t t = 1000u;
        uint32_t wait = 0u, longest = 0u;
        stood(c, t, 200u);
        c.copied = c.written;
        for (uint32_t n = 0u; n < 2000u; ++n) {
            c.comes(4u);
            c.copied = c.counted - n * 7u % 4u;
            c.look(++t);
            wait = c.taken < c.copied ? wait + 1u : 0u;
            if (wait > longest) longest = wait;
            assert(c.wrong == 0u);
        }
        assert(longest <= 12u && c.head.ahead == 0u);
    }
    {   // It stood, nothing came for eleven seconds, it is back: the third entry decides, five milliseconds after the second. The register is asked in time
        RingChip c;
        uint64_t t = 1000u;
        uint32_t wait = 0u, longest = 0u;
        stood(c, t, 200u);
        for (uint32_t k = 0u; k < 11000u; ++k) c.look(++t);
        c.copied = c.written;
        for (uint32_t n = 0u; n < 200u; ++n) {
            c.comes(1u);
            c.copied = c.written;
            for (uint32_t k = 0u; k < 5u; ++k) { c.look(++t); wait = c.taken != c.counted ? wait + 1u : 0u; if (wait > longest) longest = wait; }
            assert(c.wrong == 0u);
        }
        assert(longest <= 11u && c.head.ahead == 0u);
    }
    {   // A wrong word of the register is not believed 20 ms later when it has said something nearer since
        RingHead h = {};
        uint32_t reads = 0u;
        // The nearer one comes 19 ms after the wrong one, and has 20 ms of its own
        for (uint32_t k = 0u; k < 39u; ++k) assert(h.look(80u, 80u, 512u, 8u, 1000u + k, [&reads] { return reads++ < 19u ? 72u : 88u; }).head == 80u);
        assert(h.look(80u, 80u, 512u, 8u, 1039u, [] { return 88u; }).head == 88u);
    }
    {   // The register is not read while the copy brings something, and for a quiet ring every 50 ms
        RingChip c;
        c.comes(1u);
        c.copied = 1u;
        c.look(1000u);
        assert(c.taken == 1u && c.asked == 0u);
        for (uint64_t t = 1001u; t <= 2000u; ++t) for (uint32_t k = 0u; k < 4u; ++k) c.look(t);
        assert(c.asked == 20u);
        // Ahead of the copy: every millisecond, until the copy is there
        c.counted++;
        c.look(2001u);
        assert(c.asked == 21u && c.head.late == 1u);
        c.asked = 0u;
        for (uint64_t t = 2002u; t <= 2010u; ++t) for (uint32_t k = 0u; k < 4u; ++k) c.look(t);
        assert(c.asked == 9u && c.taken == 1u);
        c.write();
        c.copied = 2u;
        c.look(2011u);
        c.look(2011u);
        c.look(2012u);
        assert(c.allRight() && c.asked == 9u && c.head.rescues == 0u);
        // After a rescue every millisecond for ten seconds, then rarely again
        c.comes(1u);
        uint64_t t = 3000u;
        for (; c.taken != 3u; ++t) c.look(t);
        assert(t == 3021u);
        c.asked = 0u;
        for (; t < 13020u; ++t) c.look(t);
        assert(c.asked == 9999u);
        for (; t < 14020u; ++t) c.look(t);
        assert(c.asked == 9999u + 20u);
    }
    {   // A copy that stands still for good: a frame waits 75 ms the first time and 25 ms after that, looked at every 4 ms
        RingChip c;
        for (uint32_t n = 0u; n < 40u; ++n) {
            c.comes(1u);
            uint32_t wait = 0u;
            for (; c.taken != c.counted && wait < 400u; wait += 4u) c.look(5000u + n * 200u + wait);
            assert(c.allRight() && wait <= (n == 0u ? 76u : 28u));
        }
    }
    // A place that is none stops the ring; the record has the register's value, read for it if need be
    const auto fault = [](uint32_t dma, uint32_t tail, uint32_t reg) {
        RingHead h = {};
        const RingLook l = h.look(dma, tail, 64u, 8u, 1000u, [reg] { return reg; });
        assert(l.head == tail && (l.src == RingValid || (l.dma == dma && l.reg == reg)));
        return l.src;
    };
    for (uint32_t bad : {0xffffffffu, 64u, 7u}) {
        assert(fault(bad, 8u, 16u) == RingDma && fault(8u, bad, 16u) == RingSoftware && fault(8u, 8u, bad) == RingBar);
        assert(fault(bad, 8u, bad) == RingBar);
    }
    assert(fault(8u, 8u, 16u) == RingValid);
}

static void testDpAndHttCodecs() {
    assert(rxBaWindow(256, 0) == 0);
    assert(rxBaWindow(256, 8) == 8);
    assert(rxBaWindow(4, 16) == 4);
    assert(rxBaWindow(0, 32) == 32);
    assert(rxBaWindow(256, 256) == 256);
    assert(rxBaWindow(256, 512) == 256);
    assert(rxBaWindow(1, 64) == 0);

    // Non-overlapping REO queue descriptor pool (17 active TIDs across 200 slots, 10,000 wrap iterations)
    {
        ReoQdescPool pool;
        assert(pool.allocForTid(0u) == 0u);
        assert(pool.offsetForTid(0u) == 0u);
        pool.init(0x167000u, 512u, 17u); // capacity <= kNumTids rejected (need spare slot for renegotiation)
        assert(pool.allocForTid(0u) == 0u);
        pool.init(0x167000u, 512u, 200u);
        assert(pool.allocForTid(17u) == 0u);
        for (uint32_t t = 0u; t < 17u; ++t) {
            uint32_t off = pool.allocForTid(t);
            assert(off == 0x167000u + t * 512u);
            assert(pool.offsetForTid(t) == off);
        }
        assert(pool.activeCount() == 17u);
        for (uint32_t step = 0u; step < 10000u; ++step) {
            uint32_t tid = (step * 7u) % 16u;
            uint32_t prev = pool.offsetForTid(tid);
            uint32_t next = pool.allocForTid(tid);
            assert(next >= 0x167000u && next < 0x167000u + 200u * 512u);
            assert((next - 0x167000u) % 512u == 0u);
            assert(next != prev); // Never overwrites TID's own previous slot
            for (uint32_t other = 0u; other < 17u; ++other) {
                if (other != tid) assert(pool.offsetForTid(other) != next); // Never collides with any live TID
            }
        }
        // 500 disconnect/join cycles: releaseAll preserves cursor rotation so next join avoids just-deleted slots
        for (uint32_t j = 0u; j < 500u; ++j) {
            uint32_t prevTid0 = pool.offsetForTid(0u);
            pool.releaseAll();
            assert(pool.activeCount() == 0u && pool.offsetForTid(0u) == 0u);
            uint32_t newTid16 = pool.allocForTid(16u);
            uint32_t newTid0  = pool.allocForTid(0u);
            assert(newTid16 != 0u && newTid0 != 0u && newTid0 != prevTid0);
            for (uint32_t t = 1u; t <= 15u; ++t) assert(pool.allocForTid(t) != 0u);
            assert(pool.activeCount() == 17u);
        }
        pool.reset();
        assert(pool.cursor == 0u && pool.activeCount() == 0u);
    }

    // WMI_PEER_REORDER_QUEUE_SETUP_CMDID (0x6013) + HAL_REO_GET_QUEUE_STATS (0x119)
    {
        const uint8_t bssid[6] = { 0x80, 0xaf, 0xca, 0xb5, 0x2e, 0x47 };
        uint8_t single[40] = {};
        assert(buildWmiPeerReoSetupSingleCmd(single, 0u, bssid, 0u, 0x00000001b016e200ULL, 0u, 64u, 1u) == 40u);
        assert(opd2515_wmi::rdLe32(single + 0x00u) == opd2515_wmi::makeTlvHdr(kTlvPeerReoSetupSingle, 0x24u));
        assert(opd2515_wmi::rdLe32(single + 0x10u) == 0u);
        assert(opd2515_wmi::rdLe32(single + 0x14u) == 0xb016e200u);
        assert(opd2515_wmi::rdLe32(single + 0x18u) == 1u);
        assert(opd2515_wmi::rdLe32(single + 0x20u) == 1u);
        assert(opd2515_wmi::rdLe32(single + 0x24u) == 64u);

        uint32_t qs[10] = {};
        encodeReoCmdGetQueueStatsBe(qs, 42u, 0x00000001b016e200ULL, true);
        assert(qs[0] == 0x00009232u);
        assert(qs[1] == (42u | 0x00010000u));
        assert(qs[2] == 0xb016e200u);
        assert(qs[3] == (1u | 0x100u));
    }
    // CE, REO and WBM use different strides. A leading register must
    // wait for the same 20 ms at both the first slot and wraparound.
    for (auto [words, stride] : {std::pair{256u, 4u},   // CE2 status
                                 std::pair{1792u, 28u}, // REO status
                                 std::pair{4096u, 8u},  // REO destination
                                 std::pair{8192u, 8u},  // WBM TX completion
                                 std::pair{2048u, 8u}}) { // WBM RX release
        for (uint32_t tail : {0u, words - stride}) {
            RingHead h{};
            const uint32_t next = (tail + stride) % words;
            auto reg = [next] { return next; };
            assert(h.look(tail, tail, words, stride, 1000, reg).head == tail);
            assert(h.look(tail, tail, words, stride, 1019, reg).head == tail);
            assert(h.look(tail, tail, words, stride, 1020, reg).head == next);
            assert(h.look(tail, next, words, stride, 1021, reg).head == next);
        }
    }
    assert(invalidRingHead(8, 16, 0, 32, 8) == RingValid && invalidRingHead(24, 0, 24, 32, 8) == RingValid);
    for (uint32_t bad : {0xffffffffu, 32u, 7u}) {
        assert(invalidRingHead(8, bad, 8, 32, 8) == RingBar && invalidRingHead(16, bad, 8, 32, 8) == RingBar);
        assert(invalidRingHead(bad, 8, 8, 32, 8) == RingDma && invalidRingHead(0, 8, bad, 32, 8) == RingSoftware);
        assert(invalidRingHead(bad, bad, bad, 32, 8) == RingBar);
        assert(invalidRingHead(bad, 8, bad, 32, 8) == RingDma);
    }
    testRingHead();
    assert(!validRingOffset(0, 32, 0));
    assert(!validRingOffset(0, 0, 8));
    // 1. BAR window translator (hal_get_window_address_7750)
    assert(socToBar7750(0x00a38500u) == kBarReo2Sw1R0);
    assert(socToBar7750(0x00a44918u) == kBarTclData0R0);
    assert(socToBar7750(0x00a34d3cu) == kBarWbmIdleLinkR0);
    assert(socToBar7750(0x00a34e08u) == kBarWbm2Sw0R0);
    assert(socToBar7750(0x00a34f70u) == kBarWbm2Sw3R0);
    assert(socToBar7750(0x01b81000u) == 0x101000u);

    // 2. HTT H2T messages
    uint32_t verReq[1] = { 0xdeadbeefu };
    assert(buildHttVersionReq(verReq) == 4u && verReq[0] == 0u);

    uint32_t sringMsg[14] = {};
    assert(buildHttSringSetupRxdmaBuf(sringMsg, 0xb0130000ULL, 256u, 0xb0128400ULL, 0xb0128440ULL, 2048u) == 56u);
    assert(sringMsg[0] == 0x0205000bu);
    assert(sringMsg[1] == 0xb0130000u && sringMsg[2] == 0u);
    assert(sringMsg[3] == ((256u * 2u) | (2u << 16)));
    assert(sringMsg[12] == 0u);

    uint32_t mgmtSring[14] = {};
    assert(buildHttSringSetupMgmtRxBuf(mgmtSring, 0xb0142000ULL, kMgmtRxSrngEntries, 0xb0150300ULL, 0xb0150340ULL) == 56u);
    assert(mgmtSring[0] == 0x020f000bu); // htt_ring_id=0x0f, ring_type=2 (SW_TO_HW)
    assert(mgmtSring[1] == 0xb0142000u && mgmtSring[2] == 0u);
    assert(mgmtSring[3] == 0x00020100u); // 256 dwords, entry_size=2
    assert(mgmtSring[4] == 0xb0150300u && mgmtSring[6] == 0xb0150340u);
    uint32_t mgmtDesc[2] = {};
    encodeMgmtRxBufDesc(mgmtDesc, 0x1b0400000ULL, 42u);
    assert(mgmtDesc[0] == 0xb0400000u);
    assert(mgmtDesc[1] == (0x1u | (42u << 12))); // rbm=0
    assert(mgmtRxSrngAvailToReap(254u, 0u, 256u) == 0u);   // idle (1 empty slot)
    assert(mgmtRxSrngAvailToReap(254u, 10u, 256u) == 5u);  // 5 filled frames
    assert(mgmtRxSrngAvailToReap(10u, 20u, 256u) == 4u);   // mid-ring wrap check
    assert(kWmiPdevParamMgmtRxReapThr == 0xf6u);

    uint32_t cfgMsg[29] = {};
    assert(buildHttRxRingSelectionCfg(cfgMsg, 2048u) == 116u);
    assert(cfgMsg[0] == 0x0400010cu); // pdev_id=1 (mac0), ring_id=0 (htt_h2t_rx_ring_cfg @ 0x3b1c90 & 0x3b1de8)
    assert(cfgMsg[1] == 2048u);
    assert(cfgMsg[4] == 0x01000000u);
    assert(cfgMsg[5] == 0x01240000u);
    assert(cfgMsg[6] == 0x0000000du);
    assert(cfgMsg[7] == 0x00000078u);
    assert(cfgMsg[8] == 0x00400000u);
    assert(cfgMsg[9] == 0x00000000u);
    assert(cfgMsg[11] == 0x00800000u); // rx_word_mask_subscribe_enable (dp_rx_word_mask_subscribe_be)
    assert(cfgMsg[14] == 0x000007b8u); // hal_rx_mpdu_start_wmask_get_be
    assert(cfgMsg[15] == 0x000115cau); // hal_rx_msdu_end_wmask_get_be
    assert(buildHttRxRingSelectionCfg(cfgMsg, 2048u, 2u) == 116u);
    assert(cfgMsg[0] == 0x0400020cu); // pdev_id=2 (mac1)

    // 3. TCL_DATA_CMD -> WBM2SW_RELEASE roundtrip (EAPOL + normal data BE TID=0 overwrite)
    uint32_t tcl[8] = {};
    encodeTclDataCmd(tcl, 0xb0220800ULL, 0x123u, 135u, 0u, 0u, true);
    assert(tcl[0] == 0xb0220800u);
    assert(((tcl[1] >> 8) & 0xfu) == kRbmTxSw0);
    assert(((tcl[1] >> 12) & 0xfffffu) == 0x123u);
    assert((tcl[2] & 0x300u) == 0x300u);
    assert((tcl[4] & 0xffffu) == 135u);
    assert(tcl[5] == 0x00000067u); // tid=6 | overwrite(0x1) | stock eapol flags(0x6) @ dp_tx_hw_enqueue_be:0x3ae7f4

    uint32_t tclData[8] = {};
    encodeTclDataCmd(tclData, 0xb0600000ULL, 0x3ffu, 1514u, 0u, 0u, false);
    assert(tclData[2] == 0u && tclData[4] == 1514u && tclData[5] == 0x00000001u); // hlos_tid_overwrite=1, tid=0 (BE)

    // The hotspot: only the word for the firmware is its own (tcl_data_cmd.h of the wcn7750: command number 0x0c[31:16]).
    assert(tclVdevWord(0u) == 0x401u && tclVdevWord(1u) == 0x405u && tclVdevWord(2u) == 0x409u);
    for (bool key : { true, false }) {
        uint32_t stock[8], ap[8];
        encodeTclDataCmd(stock, 0xb0600000ULL, 7u, key ? 113u : 1514u, 2u, 2u, key);
        assert(stock[2] == (key ? 0x308u : 0x008u) && stock[3] == 0u && stock[4] == (key ? 113u : 1514u) && stock[5] == (key ? 0x02000067u : 0x02000001u));
        std::memcpy(ap, stock, sizeof(ap));
        tclForApVdev(ap, 2u);
        assert(ap[3] == 0x04090000u);
        ap[3] = 0u;
        assert(std::memcmp(ap, stock, sizeof(ap)) == 0);
    }

    // Verified WBM active-ring enable & REO PN-in-dest BAR offsets (wpss_seg06.elf @ 0xc0138a5c, hal_reo_enable_pn_in_dest_7750)
    assert(kBarWbmGlobalCtrl == 0x0b4000u && kBarWbmInRelEn == 0x0b4014u);
    assert(kBarWbmLinkEn == 0x0b4020u && kBarWbmOutRelEn == 0x0b4030u);
    assert(kBarReoEnablePnInDest == 0x0b8068u);

    // Real hardware WBM2SW3 RXDMA error MSDU descriptor (Boot #98c): w2=0x00200009
    //   src=1 (RXDMA), bm_action=1 (bits[5:3], WBM unpacked MSDU from link desc),
    //   buffer_or_desc_type=0 (bits[8:6] = RAW_BUFFER/MSDU, NOT a link desc!), rxdmaErr=4.
    uint32_t wbmRxdmaMsdu[8] = { 0xb03a0000u, (5u << 8) | (36u << 12), 0x00200009u };
    WbmRxErrInfo weMsdu = decodeWbmRxErrDesc(wbmRxdmaMsdu);
    assert(weMsdu.swCookie == 36u && weMsdu.errSrc == 1u && weMsdu.rxdmaErrCode == 4u && !weMsdu.isLinkDesc);

    // True MSDU_LINK_DESC has buffer_or_desc_type=1 at bits[8:6] (0x40), e.g. w2=0x00000044
    uint32_t wbmErr[8] = { 0xb03a0000u, (1u << 8) | (35u << 12), 0x00000044u };
    WbmRxErrInfo we = decodeWbmRxErrDesc(wbmErr);
    assert(we.swCookie == 35u && we.errSrc == 4u && we.isLinkDesc && we.peerId == 0u);
    // Peer meta data at byte 16 (wbm_release_ring_rx.h of the wcn7750); peer id in bits 12:0, multi-link flag in bit 13
    wbmErr[4] = 0xffffe005u;
    assert(decodeWbmRxErrDesc(wbmErr).peerId == 5u);

    uint32_t wbm[8] = {};
    wbm[0] = tcl[0];
    wbm[1] = tcl[1];
    wbm[2] = 0u; // TQM source, FRAME_ACKED(0), hw_cc_done=0
    TxCompInfo comp = decodeWbmTxComp(wbm);
    assert(!comp.hwCcDone && comp.swCookie == 0x123u && comp.releaseReason == 0u);

    // OPPO ffca906674b2, WCN7750 wbm2sw_completion_ring_tx.h and htt.h V3.
    // Both sources have reason 2. Only TQM reports a peer r2 event.
    bool busy[] = {true, false};
    auto classify = [&](uint32_t word2, uint32_t cookie) {
        const uint32_t record[8] = {0x00600000u, 0x501u | (cookie << 12), word2};
        return decodeWbmTxComp(record).disposition(busy);
    };
    assert(classify(0x00000000u, 1) == TxReturn);
    assert(classify(0x00000003u, 1) == TxReturn);
    assert(classify(0x0000a000u, 1) == TxReturn);  // TQM 5
    assert(classify(0x0000a003u, 1) == TxMecNotice);
    for (uint32_t src : {1u, 2u, 4u, 5u, 6u, 7u}) assert(classify(src, 1) == TxOtherSource);
    for (uint32_t src : {0u, 3u}) {
        assert(classify(src | 0x80000000u, 1) == TxWbmError);
        assert(classify(src | 0x40000000u, 1) == TxConverted);
        assert(classify(src, 0) == TxBadCookie);
        assert(classify(src, 3) == TxBadCookie);
        assert(classify(src, 2) == TxIdleSlot);
    }
    busy[1] = true;
    assert(classify(3, 2) == TxReturn);
    busy[1] = false;
    assert(classify(3, 2) == TxIdleSlot);
    wbm[2] = 0x4000u;
    assert(decodeWbmTxComp(wbm).tqmR2());
    wbm[2] = 0x4003u; // FW TTL
    assert(!decodeWbmTxComp(wbm).tqmR2());

    // 4. RXDMA_BUF -> REO_DEST -> rx_pkt_tlvs (120B + l3_header_padding=2!)
    uint32_t rxd[2] = {};
    encodeRxdmaBufDesc(rxd, 0xb02a0000ULL, 0x45u);
    assert(rxd[0] == 0xb02a0000u);
    assert(((rxd[1] >> 8) & 0xfu) == kRbmRxSw3);
    assert(((rxd[1] >> 12) & 0xfffffu) == 0x45u);

    uint32_t reo[8] = {};
    reo[0] = rxd[0];
    reo[1] = rxd[1];
    reo[4] = 1u | (1u << 2) | (60u << 3); // first=1, last=1(bit2), len=60
    reo[7] = (2u << 1);                    // push_reason=fast_path, buf_type=0
    ReoDestInfo ri = decodeReoDestDesc(reo);
    assert(!ri.isLinkDesc && ri.swCookie == 0x45u && ri.firstMsdu && ri.lastMsdu && ri.msduLen == 60u && ri.pushReason == 2u);
    // Peer meta data at byte 12 (reo_destination_ring.h of the wcn7750)
    assert(ri.peerId == 0u);
    reo[3] = 0xffffe009u;
    assert(decodeReoDestDesc(reo).peerId == 9u);
    // hal_be_tx.h, bank configuration: encapsulation type in bits 2:1 (2 = Ethernet), look-up by the receiver in bit 10
    assert(kBarTclBank2 == 0x0c408cu + 8u && kTclBank2ApEthVal == ((2u << 1) | (1u << 10)));

    uint32_t qdesc[128] = {};
    encodeReoQdescBe(qdesc, 0u, 1u, 0u);
    // QoS TID 0 uses min win=2 (BA_WIN=1, RETRY=0), matching ath12k hal_reo_qdesc_setup
    assert(qdesc[0] == 0xddbeef84u && qdesc[1] == 0u && qdesc[2] == 0x08000803u && qdesc[0x20] == 0xadbeefa4u);
    encodeReoQdescBe(qdesc, 16u, 1u, 0u);
    assert(qdesc[0] == 0xddbeef84u && qdesc[1] == 16u && qdesc[2] == 0x08000163u);

    uint8_t rxBuf[256] = {};
    uint32_t w10 = (2u << 26);        // l3_header_padding = 2
    uint32_t w28 = 60u;               // msdu_len = 60
    uint32_t w2c = (2u << 8);         // decap_format = ETHERNET (2)
    uint32_t w38 = 0u;                // no errors
    uint32_t w3c = (1u << 31);        // msdu_done = 1, decrypted ok
    memcpy(rxBuf + 0x10u, &w10, 4u);
    memcpy(rxBuf + 0x28u, &w28, 4u);
    memcpy(rxBuf + 0x2cu, &w2c, 4u);
    memcpy(rxBuf + 0x38u, &w38, 4u);
    memcpy(rxBuf + 0x3cu, &w3c, 4u);
    // Place ARP EtherType 0x0806 at 0x78 + 2 + 12
    rxBuf[0x78u + 2u + 12u] = 0x08u;
    rxBuf[0x78u + 2u + 13u] = 0x06u;
    RxPktTlvInfo tlv = decodeRxPktTlvs(rxBuf);
    assert(tlv.msduDone && tlv.decryptedOk && !tlv.hasErr);
    assert(tlv.msduLen == 60u && tlv.l3Pad == 2u && tlv.decapFmt == 2u && tlv.ethOffset == 122u);
    assert(rxBuf[tlv.ethOffset + 12u] == 0x08u && rxBuf[tlv.ethOffset + 13u] == 0x06u);

    // 6b. Sender and receiver of a frame nobody could be assigned to. An open data frame (802.11-2020 9.3.2.1) to the access point
    //     02:11:22:33:44:55 from 06:aa:bb:cc:dd:ee, put where rx_mpdu_info.h of the chip has the fields: the word mask 0x7b8 keeps the eight
    //     byte words 2, 3, 4, 6, 7, 8, 9, and 0x115ca keeps 0, 2, 5, 6, 7, 9, 11, 15 of rx_msdu_end.h.
    {
        const auto mpduAt = [](uint32_t offset) {
            const uint32_t kept[7] = { 2u, 3u, 4u, 6u, 7u, 8u, 9u };
            for (uint32_t i = 0u; i < 7u; ++i) {
                if (kept[i] == offset / 8u) return 0x40u + i * 8u + offset % 8u;
            }
            assert(false);
            return 0u;
        };
        const auto msduAt = [](uint32_t offset) {
            const uint32_t kept[8] = { 0u, 2u, 5u, 6u, 7u, 9u, 11u, 15u };
            for (uint32_t i = 0u; i < 8u; ++i) {
                if (kept[i] == offset / 8u) return i * 8u + offset % 8u;
            }
            assert(false);
            return 0u;
        };
        uint8_t b[512];
        const auto set = [&b](uint32_t at, uint32_t bit, uint32_t v) {
            uint32_t w;
            std::memcpy(&w, b + at, 4u);
            w |= v << bit;
            std::memcpy(b + at, &w, 4u);
        };
        const uint8_t air[16] = { 0x08, 0x01, 0x2c, 0x00, 0x02, 0x11, 0x22, 0x33, 0x44, 0x55, 0x06, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
        const auto fill = [&]() {
            std::memset(b, 0, sizeof(b));
            set(msduAt(0x28u), 28u, 1u);                                    // FIRST_MSDU
            set(msduAt(0x7cu), 31u, 1u);                                    // MSDU_DONE
            set(mpduAt(0x20u), 0u, 1u); set(mpduAt(0x20u), 2u, 1u); set(mpduAt(0x20u), 3u, 1u);
            std::memcpy(b + mpduAt(0x38u), air, 8u);                        // frame control, duration, start of address 1
            std::memcpy(b + mpduAt(0x40u), air + 8u, 8u);
        };
        fill();
        RxSender s = decodeRxSender(b);
        assert(s.good && s.control == 0x0108u && std::memcmp(s.to, air + 4, 6) == 0 && std::memcmp(s.from, air + 10, 6) == 0);
        set(msduAt(0x78u), 29u, 1u);                                        // DECRYPT_ERR: no key for a stranger
        set(msduAt(0x78u), 28u, 1u);
        assert(decodeRxSender(b).good);
        fill(); set(msduAt(0x78u), 31u, 1u); assert(!decodeRxSender(b).good);   // FCS_ERR
        fill(); set(msduAt(0x78u), 27u, 1u); assert(!decodeRxSender(b).good);   // MPDU_LENGTH_ERR
        fill(); b[msduAt(0x28u) + 3u] = 0u;  assert(!decodeRxSender(b).good);   // a later packet of the frame: what follows is an old one's
        fill(); b[msduAt(0x7cu) + 3u] = 0u;  assert(!decodeRxSender(b).good);
        for (uint32_t bit : { 0u, 2u, 3u }) {
            fill();
            b[mpduAt(0x20u)] = static_cast<uint8_t>(b[mpduAt(0x20u)] & ~(1u << bit));
            assert(!decodeRxSender(b).good);
        }
        // hal_rx.h: source 1 RXDMA, 2 REO; pushed with an error 0; REO error 0 no queue; RXDMA error 3 decryption, 5 not encrypted, 8 parsing
        for (uint32_t src = 0u; src < 5u; ++src) {
            for (uint32_t push = 0u; push < 3u; ++push) {
                for (uint32_t code = 0u; code < 32u; ++code) {
                    const uint32_t reo[8] = { 0u, 0u, src | push << 24 | code << 26 }, dma[8] = { 0u, 0u, src | push << 17 | code << 19 };
                    assert(rxErrorNoSender(decodeWbmRxErrDesc(reo)) == (src == 2u && push == 0u && code == 0u));
                    if (src == 1u) assert(rxErrorNoSender(decodeWbmRxErrDesc(dma)) == (push == 0u && (code == 3u || code == 5u || code == 8u)));
                    const uint32_t dest[8] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, push << 1 | code << 3 };
                    assert(rxErrorNoSender(decodeReoDestDesc(dest)) == (push == 0u && code == 0u));
                }
            }
        }
    }

    // 7. WBM Idle Link scatter entry, scatter registers, and SW2WBM_RELEASE return
    uint32_t ldEnt[2] = {};
    encodeWbmLinkDescEntry(ldEnt, 0x00000000b03a0000ULL, 1u);
    assert(ldEnt[0] == 0xb03a0000u && ldEnt[1] == ((1u << 8) | (1u << 12)));

    WbmScatterRegs sr = computeWbmScatterRegs(0x00000000b0158000ULL, 4096u, 256u);
    assert(sr.regSize == 0x000000feu);
    assert(sr.regTotalSize == 0x003f0000u);
    assert(sr.regHeadLo == 0xb0158000u && sr.regHeadHi0 == 0u && sr.regHeadHi1 == 0x500u);
    assert(sr.regEndHi == ((512u & 0x1fffu) << 8));
    assert(sr.regCount == 512u && sr.regCtrl == 1u);

    uint32_t sw2wbm[8] = {};
    // Default action=0 (HAL_BM_ACTION_PUT_IN_IDLE_LIST) -> w[2] = 0x44
    encodeSw2WbmLinkReturn(sw2wbm, ldEnt[0], ldEnt[1]);
    assert(sw2wbm[0] == ldEnt[0] && sw2wbm[1] == ldEnt[1] && sw2wbm[2] == 0x44u);
    // Explicit action=1 (HAL_BM_ACTION_RELEASE_MSDU_LIST) -> w[2] = 0x4c
    encodeSw2WbmLinkReturn(sw2wbm, ldEnt[0], ldEnt[1], 1u);
    assert(sw2wbm[0] == ldEnt[0] && sw2wbm[1] == ldEnt[1] && sw2wbm[2] == 0x4cu);
}

static void testWpa2And80211Loopback() {
    // 1. Official IEEE 802.11i PBKDF2-SHA1 vectors
    uint8_t pmk[32] = {};
    assert(deriveWpa2Pmk(reinterpret_cast<const uint8_t *>("password"), 8,
                         reinterpret_cast<const uint8_t *>("IEEE"), 4, pmk));
    assert(hexEq(pmk, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e", 32));

    // 2. Hex PMK parsing (64 hex chars, as macOS airportd cipher=6 provides)
    const char *hexPmk = "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e";
    uint8_t pmk2[32] = {};
    assert(deriveWpa2Pmk(reinterpret_cast<const uint8_t *>(hexPmk), 64,
                         reinterpret_cast<const uint8_t *>("IEEE"), 4, pmk2));
    assert(memcmp(pmk, pmk2, 32) == 0);

    // 3. Official RFC 3394 AES-128 Key Wrap / Unwrap vector
    const uint8_t kek[16] = {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
    const uint8_t kd[16]  = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    uint8_t wrapped[24] = {}, unwrapped[16] = {};
    assert(aesKeyWrap(kek, kd, 16, wrapped));
    assert(hexEq(wrapped, "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5", 24));
    assert(aesKeyUnwrap(kek, wrapped, 24, unwrapped));
    assert(memcmp(unwrapped, kd, 16) == 0);

    // 4. 802.11 Auth & Assoc frame builders + parsers
    const uint8_t staMac[6] = {0x02,0x25,0x15,0x77,0x50,0x01};
    const uint8_t apMac[6]  = {0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    uint8_t assocFrm[256] = {};
    uint32_t alen = buildAssocReqFrame(assocFrm, sizeof(assocFrm), staMac, apMac,
                                       reinterpret_cast<const uint8_t *>("MyRouter"), 8, true, true, 2u);
    assert(alen > 60u && assocFrm[0] == 0x00u);

    uint8_t authResp[30] = {};
    authResp[0] = 0xb0u; opd2515_wpa2::wrLe16(authResp + 26u, 2u); opd2515_wpa2::wrLe16(authResp + 28u, 0u);
    uint16_t st = 99u, aid = 0u;
    assert(parseAuthRespFrame(authResp, sizeof(authResp), &st) && st == 0u);
    uint8_t assocResp[32] = {};
    assocResp[0] = 0x10u; opd2515_wpa2::wrLe16(assocResp + 26u, 0u); opd2515_wpa2::wrLe16(assocResp + 28u, 0xc007u);
    assert(parseAssocRespFrame(assocResp, sizeof(assocResp), &st, &aid) && st == 0u && aid == 7u);

    // 5. Full simulated AP <-> STA EAPOL M1 -> M2 -> M3 -> M4 + GTK unwrap + tampered MIC rejection
    uint8_t anonce[32], snonce[32];
    for (int i = 0; i < 32; ++i) { anonce[i] = uint8_t(0xa0 + i); snonce[i] = uint8_t(0x50 + i); }
    Wpa2Session sess;
    wpa2InitSession(&sess, staMac, apMac, pmk, snonce);

    uint8_t m1[113] = {};
    memcpy(m1, staMac, 6); memcpy(m1 + 6, apMac, 6); wrBe16(m1 + 12, 0x888eu);
    m1[14] = 2; m1[15] = 3; wrBe16(m1 + 16, 95);
    m1[18] = 2; wrBe16(m1 + 19, 0x008au); wrBe16(m1 + 21, 16); m1[30] = 1;
    memcpy(m1 + 31, anonce, 32);

    uint8_t reply[256] = {}, scratch[512] = {};
    EapolAction a1 = wpa2ProcessEapol(&sess, m1, sizeof(m1), reply, sizeof(reply), scratch);
    assert(a1.sendReply && a1.replyLen == 135u && !a1.micFailed);

    uint8_t apPtk[48] = {};
    deriveWpa2Ptk(pmk, apMac, staMac, anonce, snonce, apPtk);
    uint8_t gtkPlain[32] = { 0xdd, 22, 0x00,0x0f,0xac,0x01, 0x01,0x00 };
    for (int i = 0; i < 16; ++i) gtkPlain[8 + i] = uint8_t(0x21 + i);
    gtkPlain[24] = 0xdd;

    uint8_t m3[113 + 40] = {};
    memcpy(m3, staMac, 6); memcpy(m3 + 6, apMac, 6); wrBe16(m3 + 12, 0x888eu);
    m3[14] = 2; m3[15] = 3; wrBe16(m3 + 16, 95 + 40);
    m3[18] = 2; wrBe16(m3 + 19, 0x13cau); wrBe16(m3 + 21, 16); m3[30] = 2;
    memcpy(m3 + 31, anonce, 32);
    wrBe16(m3 + 111, 40);
    assert(aesKeyWrap(apPtk + 16, gtkPlain, 32, m3 + 113));
    uint8_t mic3[20];
    hmacSha1(apPtk, 16, m3 + 14, 4 + 95 + 40, nullptr, 0, mic3);
    memcpy(m3 + 14 + 81, mic3, 16);

    // Tampered M3 must be rejected!
    m3[115] ^= 0x80u;
    EapolAction bad = wpa2ProcessEapol(&sess, m3, sizeof(m3), reply, sizeof(reply), scratch);
    assert(bad.micFailed && !bad.sendReply);
    m3[115] ^= 0x80u;

    // Valid M3 must succeed, unwrap GTK, emit M4
    EapolAction a3 = wpa2ProcessEapol(&sess, m3, sizeof(m3), reply, sizeof(reply), scratch);
    assert(a3.sendReply && a3.replyLen == 113u && a3.installPtk && a3.installGtk && a3.completed && !a3.micFailed);
    assert(sess.gtkKeyIdx == 1u && memcmp(sess.gtk, gtkPlain + 8, 16) == 0);
}

// A key message of an access point, by IEEE 802.11-2020 12.7.2: `data` (a multiple of 8 bytes) goes out wrapped; without `ptk` no check sum
static std::vector<uint8_t> keyMessage(const uint8_t *to, const uint8_t *from, uint16_t info, uint8_t replay, const uint8_t *nonce,
                                       const std::vector<uint8_t> &data, const uint8_t *ptk) {
    const size_t n = data.empty() ? 0 : data.size() + 8;
    std::vector<uint8_t> f(113 + n, 0);
    memcpy(&f[0], to, 6); memcpy(&f[6], from, 6);
    f[12] = 0x88; f[13] = 0x8e; f[14] = 2; f[15] = 3; f[16] = uint8_t((95 + n) >> 8); f[17] = uint8_t(95 + n);
    f[18] = 2; f[19] = uint8_t(info >> 8); f[20] = uint8_t(info); f[22] = 16; f[30] = replay;
    if (nonce) memcpy(&f[31], nonce, 32);
    f[111] = uint8_t(n >> 8); f[112] = uint8_t(n);
    if (n) assert(aesKeyWrap(ptk + 16, data.data(), data.size(), &f[113]));
    if (ptk) {
        uint8_t mic[20];
        hmacSha1(ptk, 16, &f[14], f.size() - 14, nullptr, 0, mic);
        memcpy(&f[14 + 81], mic, 16);
    }
    return f;
}

// Somebody else in the network sends a message 1 to the connected station. The next group key must arrive all the same.
static void testEapolSource() {
    const uint8_t sta[6] = {0x02,0x25,0x15,0x77,0x50,0x01}, ap[6] = {0xaa,0xbb,0xcc,0xdd,0xee,0xff}, other[6] = {0x0a,1,2,3,4,5}, none[6] = {};
    uint8_t pmk[32], anonce[32], foreignNonce[32], snonce[32], ptk[48], reply[256], scratch[512];
    memset(pmk, 0x3c, 32); memset(anonce, 0xa1, 32); memset(foreignNonce, 0x77, 32); memset(snonce, 0x5a, 32);
    deriveWpa2Ptk(pmk, ap, sta, anonce, snonce, ptk);
    const auto gtk = [](uint8_t index, uint8_t fill) {
        std::vector<uint8_t> d = { 0xdd, 22, 0x00, 0x0f, 0xac, 0x01, index, 0x00 };
        d.insert(d.end(), 16, fill);
        return d;
    };
    Wpa2Session s;
    wpa2InitSession(&s, sta, ap, pmk, snonce);
    EapolSource from = {};
    from.joins();
    const auto arrives = [&](const std::vector<uint8_t> &f) {   // as dpProcessRxCookie does it
        return from.takes(&f[6], ap) ? wpa2ProcessEapol(&s, f.data(), uint32_t(f.size()), reply, sizeof(reply), scratch) : EapolAction{};
    };
    assert(arrives(keyMessage(sta, ap, 0x008a, 1, anonce, {}, nullptr)).sendReply);
    const EapolAction third = arrives(keyMessage(sta, ap, 0x13ca, 2, anonce, gtk(1, 0x21), ptk));
    assert(third.installPtk && third.installGtk && third.completed);
    // The second line of defence: the engine by itself answers it, too, but the session key stays until a message 3 proves another one
    Wpa2Session copy = s;
    const auto bad = keyMessage(sta, other, 0x008a, 9, foreignNonce, {}, nullptr);
    assert(wpa2ProcessEapol(&copy, bad.data(), uint32_t(bad.size()), reply, sizeof(reply), scratch).sendReply && memcmp(copy.ptk, ptk, 48) == 0);
    const EapolAction foreign = arrives(bad);
    assert(!foreign.sendReply && from.foreign == 1 && memcmp(s.ptk, ptk, 48) == 0);
    const EapolAction group = arrives(keyMessage(sta, ap, 0x1382, 3, nullptr, gtk(2, 0x43), ptk));
    assert(!group.micFailed && group.installGtk && !group.installPtk && group.sendReply && s.gtkKeyIdx == 2 && s.gtk[0] == 0x43);
    // An authenticator that does not use the BSSID is good until the BSSID speaks, and again in the next association
    from.joins();
    assert(from.takes(other, ap) && from.takes(other, ap) && from.takes(ap, ap) && !from.takes(other, ap) && from.takes(ap, ap) && from.foreign == 2);
    from.joins();
    assert(from.takes(other, ap) && from.foreign == 2);
    // Without an access point nobody may speak
    assert(!from.takes(other, none) && !from.takes(none, none) && from.foreign == 4);
}

static void testApple80211Abi() {
    // _Apple80211Associate2 (26C5035r): absolute wire offsets, independent of the C++ layouts.
    const uint8_t bssid[] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t raw27[656] = {1}, rawLegacy[592] = {1};
    memcpy(raw27 + 0x34, bssid, sizeof(bssid));
    memcpy(rawLegacy + 0x30, bssid, sizeof(bssid));
    AssocReq27 modern;
    AssocReqLegacy legacy;
    memcpy(&modern, raw27, sizeof(modern));
    memcpy(&legacy, rawLegacy, sizeof(legacy));
    assert(memcmp(modern.network.bssid, bssid, 6) == 0);
    assert(memcmp(legacy.network.bssid, bssid, 6) == 0);
    assert(hasJoinBssid(modern.network.bssid) && !hasJoinBssid(nullptr));
    const uint8_t zero[6] = {};
    assert(!hasJoinBssid(zero));

    assert(kCapsBytes == 23u);
    uint8_t caps[kCapsBytes] = {};
    fillCardCaps(caps);
    // Bit 22 (NAMED_SCAN) and Bit 46 (SCAN_DONE_EVENT) MUST be set for macOS 27.3 airportd!
    assert((caps[22u / 8u] & (1u << (22u % 8u))) != 0u);
    assert((caps[46u / 8u] & (1u << (46u % 8u))) != 0u);
    // Bits 48/49 (MFP_CAPABLE/MFP_REQUIRED) and 75/76 (WPA3 SAE / SAE_SHA256) MUST be set
    assert((caps[48u / 8u] & (1u << (48u % 8u))) != 0u);
    assert((caps[49u / 8u] & (1u << (49u % 8u))) != 0u);
    assert((caps[75u / 8u] & (1u << (75u % 8u))) != 0u);
    assert((caps[76u / 8u] & (1u << (76u % 8u))) != 0u);

    // 6 GHz channel 2 has a separate center frequency from the 5955..7115 MHz grid.
    WifiChannel ch6g = {};
    fillChannel(ch6g, 5935u);
    assert(ch6g.channel == 2u && ch6g.flags == 0x2002u);
    assert(channelToMhz(ch6g.channel, ch6g.flags) == 5935u);
    fillChannel(ch6g, 5955u);
    assert(ch6g.channel == 1u && ch6g.flags == 0x2002u);
    assert(channelToMhz(1u, 0x2002u) == 5955u);
    fillChannel(ch6g, 6135u);
    assert(ch6g.channel == 37u && ch6g.flags == 0x2002u);
    assert(channelToMhz(37u, 0x2002u) == 6135u);
    // The channel of the connection names its width; the band's flag stays. System Information showed 20 MHz for every connection.
    for (const auto &w : { std::pair<uint32_t, uint32_t>{ 20u, 0x2u }, { 40u, 0x4u }, { 80u, 0x400u }, { 160u, 0x800u } }) {
        WifiChannel c = {};
        fillChannel(c, 5745u);
        setChannelWidth(c, w.first);
        assert(c.channel == 149u && c.flags == (0x10u | w.second) && channelToMhz(c.channel, c.flags) == 5745u);
        setChannelWidth(c, 20u);   // and back
        assert(c.flags == 0x12u);
    }

    // DRIVER_AVAILABLE (event 55: offset +0 must remain 0, +8 = available) & CHANNELS_INFO (207)
    DriverAvailableEvent dav = {};
    dav.available = 1u;
    assert(dav.version == 0u && dav.available == 1u);
    assert(sizeof(dav) == 0xf8u && kEvDriverAvailable == 55u && kRsnIe == 46);
    assert(sizeof(ChannelsInfo) == 0x2720u);
    assert(isRadarChannelMhz(5260u) && isRadarChannelMhz(5500u) && !isRadarChannelMhz(5180u) && !isRadarChannelMhz(5745u));

    // WPA/WPA2 mixed-mode TKIP group cipher (00:0f:ac:02) parsing, AssocReq RSN IE, 32B TKIP GTK KDE, and WMI key install
    {
        const uint8_t tkipBeaconIes[22] = {
            0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
            0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
            0x00, 0x0f, 0xac, 0x02, 0x00, 0x00,
        };
        assert(parseRsnGroupCipher(tkipBeaconIes, sizeof(tkipBeaconIes)) == kRsnCipherTkip);
        uint8_t rsn[22] = {};
        fillWpa2RsnIe(rsn, kRsnCipherTkip);
        assert(rsn[0] == 0x30u && rsn[7] == kRsnCipherTkip && rsn[13] == kRsnCipherCcmp);
        const uint8_t sta[6] = {0x02,1,2,3,4,5}, ap[6] = {0x06,1,2,3,4,5};
        uint8_t assoc[256] = {};
        uint32_t alen = buildAssocReqFrame(assoc, sizeof(assoc), sta, ap,
                                           reinterpret_cast<const uint8_t *>("GDC-VIP"), 7u,
                                           false, true, 1u, kRsnCipherTkip);
        assert(alen > 40u);
        bool foundTkipRsn = false;
        for (uint32_t i = 28u; i + 22u <= alen; ++i) {
            if (memcmp(assoc + i, rsn, 22u) == 0) { foundTkipRsn = true; break; }
        }
        assert(foundTkipRsn);

        uint8_t kde[40] = { 0xdd, 38, 0x00, 0x0f, 0xac, 0x01, 0x02, 0x00 };
        for (uint32_t i = 0; i < 32u; ++i) kde[8u + i] = static_cast<uint8_t>(0xa0u + i);
        uint8_t gtk[32] = {}; uint8_t klen = 0u, kidx = 0u;
        assert(extractGtkFromKeyData(kde, sizeof(kde), gtk, &klen, &kidx));
        assert(klen == 32u && kidx == 2u && gtk[0] == 0xa0u && gtk[31] == 0xbfu);

        uint8_t swapped[32] = {};
        swapTkipMicForSta(swapped, gtk);
        for (uint32_t i = 0; i < 16u; ++i) assert(swapped[i] == static_cast<uint8_t>(0xa0u + i));
        for (uint32_t i = 0; i < 8u; ++i) {
            assert(swapped[16u + i] == static_cast<uint8_t>(0xb8u + i)); // Auth-RX -> STA-TX
            assert(swapped[24u + i] == static_cast<uint8_t>(0xb0u + i)); // Auth-TX -> STA-RX
        }
        swapTkipMicForSta(swapped, swapped); // in-place round-trip
        assert(memcmp(swapped, gtk, 32u) == 0);

        uint8_t wmiKey[160] = {};
        uint32_t wlen = buildWmiVdevInstallKeyCmd(wmiKey, sizeof(wmiKey), 0u, ap, kidx,
                                                  kWmiKeyGroup, kWmiCipherTkip, gtk, 32u, nullptr);
        assert(wlen == 0x6cu + 32u);
        assert(opd2515_wmi::rdLe32(wmiKey + 0x18u) == kWmiCipherTkip);
        assert(opd2515_wmi::rdLe32(wmiKey + 0x54u) == 32u);
        assert(opd2515_wmi::rdLe32(wmiKey + 0x58u) == 8u);
        assert(opd2515_wmi::rdLe32(wmiKey + 0x5cu) == 8u);
    }

    // kScanReqMultiple (86) SSID & channel list parser (0x200 scanType, 0x210 chan_count)
    uint8_t mult[0x300] = {};
    uint32_t v = 1u;
    memcpy(mult + kScanMultipleSsidCountOff, &v, 4u);
    v = 6u; memcpy(mult + kScanMultipleSsidsOff + 4u, &v, 4u);
    memcpy(mult + kScanMultipleSsidsOff + 8u, "MyWiFi", 6u);
    v = 3u; memcpy(mult + kScanMultipleTypeOff, &v, 4u);
    v = 3u; memcpy(mult + kScanMultChanCountOff, &v, 4u);
    // ch6 2.4G, ch149 5G, and 6GHz entry (flags=0x40 -> filtered out)
    uint32_t c0[3] = {1u, 6u, 0x8u}, c1[3] = {1u, 149u, 0x10u}, c2[3] = {1u, 37u, 0x40u};
    memcpy(mult + kScanMultChansOff + 0u,  c0, 12u);
    memcpy(mult + kScanMultChansOff + 12u, c1, 12u);
    memcpy(mult + kScanMultChansOff + 24u, c2, 12u);
    ScanMultipleParsed sp = {};
    assert(parseScanMultiple(mult, sizeof(mult), &sp));
    assert(sp.named == 1u && sp.wildcard == 0u && sp.scanType == 3u);
    const uint8_t *tSsid = nullptr; uint32_t tLen = 0u;
    pickScanMultipleTarget(sp, &tSsid, &tLen);
    assert(tLen == 6u && memcmp(tSsid, "MyWiFi", 6u) == 0);
    uint32_t freqs[kScanMaxFreqs] = {};
    assert(parseScanFrequencies(mult, sizeof(mult), kScanMultChanCountOff, kScanMultChansOff, freqs) == 2u);
    assert(freqs[0] == 2437u && freqs[1] == 5745u);

    // #357: airportd mixed three named SSIDs with a wildcard on 25 and 13 channels.
    assert(!scanBypassesAwdlGuard(3u, true, 25u));
    assert(!scanBypassesAwdlGuard(3u, true, 13u));
    assert(!scanBypassesAwdlGuard(1u, true, 0u)); // default channel list
    assert(!scanBypassesAwdlGuard(1u, true, 4u));
    assert(!scanBypassesAwdlGuard(0u, true, 4u));
    assert(scanBypassesAwdlGuard(1u, true, 1u)); // Instant Hotspot
    assert(scanBypassesAwdlGuard(3u, true, 3u));
    assert(scanBypassesAwdlGuard(0u, true, 3u));
    assert(scanBypassesAwdlGuard(1u, false, 0u));
    assert(scanBypassesAwdlGuard(3u, false, 25u));

    // Multi-SSID WMI_START_SCAN + targeted connected 110ms dwell (Instant Hotspot ch 149)
    {
        uint8_t ssids[2][32] = {};
        uint8_t slens[2] = { 12u, 7u };
        memcpy(ssids[0], "DingHotspot!", 12u);
        memcpy(ssids[1], "GDC-VIP", 7u);
        uint32_t oneF[1] = { 5745u };
        uint32_t fiveF[5] = { 5180u, 5200u, 5220u, 5240u, 5745u };
        uint8_t cmd[1024] = {};
        uint32_t clen = buildWmiStartScanCmdMulti(cmd, sizeof(cmd), 7u, 0u, oneF, 1u, ssids, slens, 2u, true, false, true);
        assert(clen == 0xccu + 4u + 72u + 8u);
        assert(opd2515_wmi::rdLe32(cmd + 0x18u) == 110u); // targeted connected dwell=110ms
        assert(opd2515_wmi::rdLe32(cmd + 0x90u) == 110u); // 2G targeted dwell=110ms
        assert(opd2515_wmi::rdLe32(cmd + 0x3cu) == 0x00800c2eu); // BCAST_PROBE_REQ + STATIC when wildcard=true
        assert(opd2515_wmi::rdLe32(cmd + 0x4cu) == 2u);   // num_ssids=2
        // Directed-only (wildcard=false) clears BCAST_PROBE_REQ bit 1; broad connected scan keeps dwell=40ms
        uint32_t clen2 = buildWmiStartScanCmdMulti(cmd, sizeof(cmd), 8u, 0u, fiveF, 5u, ssids, slens, 2u, false, false, true);
        assert(clen2 == 0xccu + 20u + 72u + 8u);
        assert(opd2515_wmi::rdLe32(cmd + 0x18u) == 40u);
        assert(opd2515_wmi::rdLe32(cmd + 0x3cu) == 0x00800c2cu);
    }

    // IE boundary trimmer must drop partial trailing TLV
    const uint8_t rawIes[10] = { 0, 2, 'A', 'B', 48, 8, 1, 2, 3, 4 }; // second IE truncated (claims len 8, only 4 left)
    assert(trimIeToBoundary(rawIes, sizeof(rawIes), sizeof(rawIes)) == 4u);

    // 802.11 Deauth builder & WMI kickout/roam event IDs
    const uint8_t staMac[6] = {0x02,0x25,0x15,0x77,0x50,0x01}, apMac[6] = {0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    uint8_t deauth[32] = {};
    assert(buildDeauthFrame(deauth, sizeof(deauth), staMac, apMac, 3u, 9u) == 26u);
    assert(deauth[0] == 0xc0u && deauth[24] == 3u && deauth[25] == 0u);
    assert(kWmiEvtPeerStaKickout == 0x00006001u && kWmiEvtRoam == 0x0000b001u);

    ScanResult sr = {};
    fillChannel(sr.ch, 5180u);
    assert(sr.ch.channel == 36u && (sr.ch.flags & 0x10u) != 0u);
    const uint8_t fakeIe[6] = { 0x30, 0x04, 1, 2, 3, 4 };
    stampScanResult(sr, fakeIe, sizeof(fakeIe), 500u, 10000000000ULL, kScanResultBytes);
    assert(sr.elements_length == 6u && sr.timestamp == 9500000000ULL);
    // A smaller Apple80211 caller buffer must still contain complete 802.11 IEs.
    const uint8_t ies[] = {0, 1, 'X', 3, 1, 6}; // SSID, DS Parameter Set
    for (unsigned room = 0; room <= sizeof(ies); ++room) {
        stampScanResult(sr, ies, sizeof(ies), 0, 1, kScanElementsOff + room);
        assert(sr.elements_length == (room < 3 ? 0 : room < 6 ? 3 : 6));
    }
}

static void testHttAddbaAndReoCmd() {
    // 1. HTT_T2H_MSG_TYPE_PEER_MAP_V2 (30) & V3 (43)
    const uint8_t pm[12] = { 30u, 1u, 0x2a, 0x00, 0x26, 0xd8, 0x41, 0x39, 0x58, 0xbe, 0, 0 };
    HttPeerMapInfo pmi = decodeHttT2hPeerMap(pm, sizeof(pm));
    assert(pmi.valid && pmi.vdevId == 1u && pmi.peerId == 0x002au);
    assert(pmi.mac[0] == 0x26u && pmi.mac[5] == 0xbeu && !pmi.hasAst);
    // Address entry, htt.h: version 2 has it at 0x08[31:16], the hash at 0x0c[15:0], queues of the first entry at 0x10[19:16];
    // version 3 at 0x0c[15:0], cache set at 0x0c[19:16], queues at 0x0c[31:24]
    uint8_t pmLong[32] = { 30u, 2u, 0x07, 0x00, 0x26, 0xd8, 0x41, 0x39, 0x58, 0xbe, 0x34, 0x12, 0xab, 0xcd, 0xfa, 0x04, 0xff, 0xff, 0xf5, 0xff };
    pmi = decodeHttT2hPeerMap(pmLong, sizeof(pmLong));
    assert(pmi.valid && pmi.hasAst && pmi.vdevId == 2u && pmi.peerId == 7u && pmi.ast == 0x1234u && pmi.cacheSet == 0xbu && pmi.queues == 5u);
    pmLong[0] = 43u;
    pmi = decodeHttT2hPeerMap(pmLong, sizeof(pmLong));
    assert(pmi.valid && pmi.hasAst && pmi.ast == 0xcdabu && pmi.cacheSet == 0xau && pmi.queues == 4u);
    assert(!decodeHttT2hPeerMap(pmLong, 19u).hasAst && decodeHttT2hPeerMap(pmLong, 20u).hasAst);

    // 2. HTT_T2H_MSG_TYPE_RX_ADDBA (5): win_size=(w0>>8)&0xff + 1, tid=(w0>>16)&0xf, peer_id=(w0>>20)&0xfff
    uint32_t addba1 = 5u | (63u << 8) | (0u << 16) | (0x2au << 20);
    HttRxAddbaInfo a1 = decodeHttT2hRxAddba(reinterpret_cast<const uint8_t *>(&addba1), 4u);
    assert(a1.valid && a1.peerId == 0x2au && a1.tid == 0u && a1.winSize == 64u);

    // 3. HTT_T2H_MSG_TYPE_RX_ADDBA_V2 (49): tid=(w0>>16)&0xf, peer_id=(w0>>20)&0xfff, win_size=le16(htt+4)&0x1fff
    uint8_t addba2[8] = {};
    uint32_t w0 = 49u | (6u << 16) | (0x123u << 20);
    memcpy(addba2, &w0, 4u);
    addba2[4] = 0x00u; addba2[5] = 0x01u; // win_size = 256
    HttRxAddbaInfo a2 = decodeHttT2hRxAddba(addba2, sizeof(addba2));
    assert(a2.valid && a2.peerId == 0x123u && a2.tid == 6u && a2.winSize == 256u);

    // 4. REO_UPDATE_RX_REO_QUEUE (40 B, hal_reo_send_cmd_be @ 0x423354..0x42366c)
    uint32_t cmd[10] = {};
    encodeReoCmdUpdateRxQueueBe(cmd, 7u, 0x01ab240000ULL, 256u, true);
    assert(cmd[0] == 0x000092a6u);
    assert(cmd[1] == 0x00010007u);
    assert(cmd[2] == 0xab240000u);
    // UPD_RETRY(15) | UPD_BA_WINDOW_SIZE(18) | UPD_SEQ_2K_ERR(27) | UPD_PN_ERR(28) | addrHi=1
    assert(cmd[3] == 0x18048001u);
    assert(cmd[4] == 0u); // RETRY=0
    assert(cmd[5] == 255u);
    assert(cmd[6] == 0u && cmd[9] == 0u);

    // 4b. REO_UPDATE_RX_REO_QUEUE with SSN=2 (ADDBA_REQ) & DELBA reset (baWinSize=1)
    // SVLD=0 (bit 12 clear) per qca-wifi-host-cmn dp_rx_tid_update_wifi3 dp_set_ssn_valid_flag(0)
    encodeReoCmdUpdateRxQueueBe(cmd, 8u, 0x00be7ac800ULL, 64u, true, 2u);
    assert(cmd[3] == 0x1e048000u); // UPD_RETRY(15)|UPD_BA_WIN(18)|UPD_SVLD(25)|UPD_SSN(26)|UPD_2K(27)|UPD_PN(28)
    assert(cmd[5] == (63u | (2u << 13)));
    encodeReoCmdUpdateRxQueueBe(cmd, 8u, 0x00be7ac800ULL, 64u, true, 0u);
    assert(cmd[5] == 63u);
    encodeReoCmdUpdateRxQueueBe(cmd, 8u, 0x00be7ac800ULL, 64u, true, 4095u);
    assert(cmd[5] == (63u | (4095u << 13)));
    encodeReoCmdUpdateRxQueueBe(cmd, 9u, 0x00be7ac800ULL, 1u, true);
    assert(cmd[3] == 0x1a048000u);
    assert(cmd[5] == 1u); // DELBA resets QoS window to min 2 (win-1=1), SVLD=0, RETRY=0

    // 5. Stock OPD2515 trace seq=1764 (ADDBA_REQ) -> seq=1766 (ADDBA_RESP) byte-for-byte match!
    const uint8_t stockAddbaReq[33] = {
        0xd0,0x00,0x32,0x00, 0xc2,0xa1,0xe0,0x12,0xd0,0xac, 0xd0,0x76,0xe7,0xcc,0x4a,0x35,
        0xd0,0x76,0xe7,0xcc,0x4a,0x35, 0xa0,0x78,
        0x03,0x00,0x01,0x06,0x10,0x00,0x00,0x20,0x00
    };
    auto req = opd2515_wpa2::parseAddbaReqFrame(stockAddbaReq, sizeof(stockAddbaReq));
    assert(req.valid && req.dialogToken == 1u && !req.amsdu && req.immBa &&
           req.tid == 1u && req.bufSize == 64u && req.timeout == 0u && req.ssn == 2u);

    uint8_t addbaResp[36] = {};
    uint32_t rlen = opd2515_wpa2::buildAddbaRespFrame(
        addbaResp, sizeof(addbaResp),
        stockAddbaReq + 10u, stockAddbaReq + 4u, stockAddbaReq + 16u,
        0x817u, req.dialogToken, 0u, req.tid, 64u, false, 0u);
    const uint8_t stockAddbaResp[33] = {
        0xd0,0x00,0x00,0x00, 0xd0,0x76,0xe7,0xcc,0x4a,0x35, 0xc2,0xa1,0xe0,0x12,0xd0,0xac,
        0xd0,0x76,0xe7,0xcc,0x4a,0x35, 0x70,0x81,
        0x03,0x01,0x01,0x00,0x00,0x06,0x10,0x00,0x00
    };
    assert(rlen == 33u && memcmp(addbaResp, stockAddbaResp, 33u) == 0);

    // 6. DELBA parser & VHT80 IE detector + VHT80 AssocReq builder
    uint8_t delbaFrm[30] = {};
    delbaFrm[0] = 0xd0u; delbaFrm[24] = 0x03u; delbaFrm[25] = 0x02u;
    opd2515_wpa2::wrLe16(delbaFrm + 26u, static_cast<uint16_t>((4u << 12) | 0x0800u));
    opd2515_wpa2::wrLe16(delbaFrm + 28u, 37u);
    auto del = opd2515_wpa2::parseDelbaFrame(delbaFrm, sizeof(delbaFrm));
    assert(del.valid && del.initiator && del.tid == 4u && del.reason == 37u);

    const uint8_t vhtIes[21] = {
        191u, 12u, 0xb0,0x01,0xc0,0x31, 0xfa,0xff,0x0c,0x03, 0xfa,0xff,0x0c,0x03,
        192u,  5u, 1u, 155u, 0u, 0xfc, 0xff
    };
    assert(opd2515_wpa2::apSupportsVht80(vhtIes, sizeof(vhtIes)));
    const uint8_t sta[6] = {0x02,1,2,3,4,5}, ap[6] = {0x06,1,2,3,4,5};
    uint8_t assocVht[256] = {};
    uint32_t alenVht = buildAssocReqFrame(assocVht, sizeof(assocVht), sta, ap,
                                          reinterpret_cast<const uint8_t *>("TP-LINK_5G"), 10u,
                                          true, true, 3u, kRsnCipherCcmp, true);
    assert(alenVht > 100u);
    bool foundVhtCap = false;
    for (uint32_t i = 28u; i + 14u <= alenVht; ++i) {
        if (assocVht[i] == 191u && assocVht[i + 1u] == 12u &&
            assocVht[i + 2u] == 0xb0u && assocVht[i + 5u] == 0x31u) {
            foundVhtCap = true; break;
        }
    }
    assert(foundVhtCap);
}

// Independent checks: a loopback with the same implementation on both ends
// cannot detect a mutually consistent but non-interoperable SAE derivation or MIC.
static void testWpa3Interop() {
    // RFC 4493 section 4, including zero, exact-block and partial-block endings.
    const uint8_t key[] = {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c};
    const uint8_t msg[] = {
        0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
        0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
        0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
        0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10
    };
    uint8_t mac[16];
    aes128Cmac(key, nullptr, 0, mac);
    assert(hexEq(mac, "bb1d6929e95937287fa37d129b756746", 16));
    aes128Cmac(key, msg, 16, mac);
    assert(hexEq(mac, "070a16b46b4d4144f79bdd9dd04a287c", 16));
    aes128Cmac(key, msg, 40, mac);
    assert(hexEq(mac, "dfa66747de9ae63030ca32611497c827", 16));
    aes128Cmac(key, msg, 64, mac);
    assert(hexEq(mac, "51f0bebf7e3b9d92fc49741779363cfe", 16));

    // AOSP wpa_supplicant_8, common_module_tests.c, sae_tests(), group 19.
    // The test password and identifier are concatenated at the seed input.
    const uint8_t sta[] = {0x00,0x09,0x5b,0x66,0xec,0x1e}, ap[] = {0x00,0x0b,0x6b,0xd9,0x02,0x46};
    const uint8_t ssid[] = "byteme", seedInput[] = "mekmitasdigoat" "psk4internet";
    opd2515_sae::EcPoint pwe{};
    assert(opd2515_sae::derivePweH2e(ssid, sizeof(ssid)-1, sta, ap, seedInput, sizeof(seedInput)-1, &pwe));
    uint8_t xy[64];
    opd2515_sae::u256ToBe(pwe.x, xy);
    opd2515_sae::u256ToBe(pwe.y, xy + 32);
    assert(hexEq(xy, "c93049b9e64000f848201649e999f2b5c22dea69b5632c9df4d633b8aa1f6c1e"
                     "73634e94b53d82e7383a8d258199d9dc1a5ee8269d060382ccbf33e614ff59a0", 64));

    // Synthetic M1 with a PMKID KDE. Expected M2 MICs independently calculated
    // with Python hmac and OpenSSL AES-CMAC, not the driver's MIC helper.
    uint8_t pmk[32], sn[32], m1[135] = {};
    for (unsigned i = 0; i < 32; ++i) {
        pmk[i] = uint8_t(i); sn[i] = uint8_t(0x70+i); m1[31+i] = uint8_t(0x30+i);
    }
    memcpy(m1, sta, 6); memcpy(m1+6, ap, 6); wrBe16(m1+12, 0x888e);
    m1[14] = 2; m1[15] = 3; wrBe16(m1+16, 117); m1[18] = 2; wrBe16(m1+21, 16); m1[30] = 1;
    wrBe16(m1+111, 22);
    const uint8_t kde[] = {0xdd,20,0,0x0f,0xac,4};
    memcpy(m1+113, kde, sizeof(kde));
    const struct { uint8_t akm; bool h2e; uint16_t info; uint32_t len; const char *mic; } cases[] = {
        {kRsnAkmSae,       false, 0x0088, 141, "c55228aed7aa5b4e6b365987f5dca5a9"},
        {kRsnAkmSae,       true,  0x0088, 144, "f20803947cb53a3a5c081f5724fe8f62"},
        {kRsnAkmPskSha256, false, 0x008b, 141, "f31a5531de18f0322f19b9d7d916f499"},
        {kRsnAkmEap,       false, 0x008a, 135, "c977316e427329efa334ee5b3aa6cdde"},
        {kRsnAkmPsk,       false, 0x008a, 135, "2b04071e9f0eb4c3e060beaf0f511f6e"}
    };
    for (const auto &v : cases) {
        Wpa2Session s{};
        uint8_t reply[256] = {}, scratch[512] = {};
        // PMF is an explicit AKM property for SAE/PSK-SHA256; ordinary WPA2-EAP
        // follows the AP RSN capability and is false for the MFPC-only enterprise AP.
        const bool pmfEnabled = (v.akm == kRsnAkmSae || v.akm == kRsnAkmPskSha256);
        wpa2InitSession(&s, sta, ap, pmk, sn, kRsnCipherCcmp, v.akm, pmfEnabled, v.h2e);
        wrBe16(m1+19, v.info);
        auto a = wpa2ProcessEapol(&s, m1, sizeof(m1), reply, sizeof(reply), scratch);
        assert(a.sendReply && a.replyLen == v.len && hexEq(reply+95, v.mic, 16));
        if (v.akm == kRsnAkmEap) {
            // M2 must advertise 00:0F:AC:01 (802.1X/EAP), not clamp to PSK suite 02.
            assert(reply[113u] == 48u && reply[114u] == 20u);
            assert(reply[113u + 16u] == 0x00u && reply[113u + 17u] == 0x0fu &&
                   reply[113u + 18u] == 0xacu && reply[113u + 19u] == kRsnAkmEap);
        }
        if (v.akm == kRsnAkmSae) {
            // Independent M3/M4 fixture. AES key wrap of GTK 00..0f, replay counter 2.
            const uint8_t m3Body[] = {
                0x02,0x03,0x00,0x7f,0x02,0x13,0xc8,0x00,0x10,0x00,0x00,0x00,
                0x00,0x00,0x00,0x00,0x02,0x30,0x31,0x32,0x33,0x34,0x35,0x36,
                0x37,0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f,0x40,0x41,0x42,
                0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x4b,0x4c,0x4d,0x4e,
                0x4f,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x93,0x55,0xef,
                0x04,0xb3,0x1a,0xdf,0x35,0x6c,0xf9,0x00,0x6a,0x60,0xfc,0xad,
                0x6c,0x00,0x20,0x78,0x1a,0x1f,0x76,0x23,0x84,0xa5,0x2f,0xe8,
                0x45,0xd8,0x2b,0xd5,0x58,0xaa,0xc2,0xe3,0x88,0x7a,0xb0,0x08,
                0x0c,0xa8,0x08,0x36,0x54,0x3f,0x82,0xd9,0x1a,0xb0,0x9d
            };
            uint8_t m3[14 + sizeof(m3Body)] = {};
            memcpy(m3, m1, 14);
            memcpy(m3+14, m3Body, sizeof(m3Body));
            auto ok = wpa2ProcessEapol(&s, m3, sizeof(m3), reply, sizeof(reply), scratch);
            assert(ok.completed && ok.sendReply && ok.installPtk && ok.installGtk && !ok.micFailed);
            assert(ok.replyLen == 113 && hexEq(reply+95, "3323d94f7dacbbc6ed171e59625fce04", 16));
        }
    }
}

static void testWpa3SaePmfAndHe160() {
    using namespace opd2515_sae;

    // 1. Official FIPS 180-4 SHA-256 vectors
    uint8_t digest[32] = {};
    sha256(nullptr, 0u, digest);
    assert(hexEq(digest, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", 32));
    sha256(reinterpret_cast<const uint8_t *>("abc"), 3u, digest);
    assert(hexEq(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 32));

    // 2. Official RFC 4231 HMAC-SHA256 test case 2
    hmacSha256(reinterpret_cast<const uint8_t *>("Jefe"), 4u,
               reinterpret_cast<const uint8_t *>("what do ya want for nothing?"), 28u,
               nullptr, 0u, digest);
    assert(hexEq(digest, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", 32));

    // 3. NIST P-256 elliptic curve identities
    static constexpr EcPoint kP256_G = {
        {{ 0xf4a13945d898c296ULL, 0x77037d812deb33a0ULL, 0xf8bce6e563a440f2ULL, 0x6b17d1f2e12c4247ULL }},
        {{ 0xcbb6406837bf51f5ULL, 0x2bce33576b315eceULL, 0x8ee7eb4a7c0f9e16ULL, 0x4fe342e2fe1a7f9bULL }},
        false
    };
    assert(ecIsOnCurve(kP256_G));
    EcPoint g2a, g2b, gInf, gNeg, gSum;
    static constexpr U256 kTwo = {{ 2ULL, 0, 0, 0 }};
    ecMul(kTwo, kP256_G, &g2a);
    ecAdd(kP256_G, kP256_G, &g2b);
    assert(ecIsOnCurve(g2a) && u256Cmp(g2a.x, g2b.x) == 0 && u256Cmp(g2a.y, g2b.y) == 0);
    ecMul(kP256_Q, kP256_G, &gInf);
    assert(gInf.inf);
    ecNeg(kP256_G, &gNeg);
    ecAdd(kP256_G, gNeg, &gSum);
    assert(gSum.inf);

    // 4. Full STA <-> AP SAE Dragonfly loopback (both Hunting-and-Pecking AND H2E + Anti-Clogging + bad passphrase)
    const uint8_t staMac[6] = { 0x02, 0x25, 0x15, 0x77, 0x50, 0x01 };
    const uint8_t apMac[6]  = { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01 };
    const uint8_t ssid[]    = "OPD2515-WPA3";
    const uint8_t pass[]    = "SuperSecretWPA3!";
    const uint8_t badPass[] = "WrongPassword99!";
    uint8_t entSta[64], entAp[64];
    for (int i = 0; i < 64; ++i) { entSta[i] = uint8_t(0x11 + i); entAp[i] = uint8_t(0x91 + i); }

    for (int mode = 0; mode < 2; ++mode) {
        const bool useH2e = (mode == 1);
        SaeSession sta, ap;
        assert(saeInit(&sta, staMac, apMac, ssid, 12u, pass, 16u, useH2e, entSta));
        assert(saeInit(&ap,  apMac, staMac, ssid, 12u, pass, 16u, useH2e, entAp));

        // 4a. Test Anti-Clogging token (status=76) challenge & retry
        uint8_t clogFrm[64] = {};
        clogFrm[0] = 0xb0u;
        opd2515_wpa2::wrLe16(clogFrm + 24u, kAuthAlgSae);
        opd2515_wpa2::wrLe16(clogFrm + 26u, 1u);
        opd2515_wpa2::wrLe16(clogFrm + 28u, kSaeStatusAntiClog);
        opd2515_wpa2::wrLe16(clogFrm + 30u, kSaeGroupP256);
        uint32_t clogLen = 32u;
        if (useH2e) {
            clogFrm[clogLen++] = 255u; clogFrm[clogLen++] = 9u; clogFrm[clogLen++] = 93u;
            for (int i = 0; i < 8; ++i) clogFrm[clogLen++] = uint8_t(0xc0 + i);
        } else {
            for (int i = 0; i < 8; ++i) clogFrm[clogLen++] = uint8_t(0xc0 + i);
        }
        uint8_t dummyConf[64]; uint32_t dummyLen = 0u;
        assert(saeProcessPeerCommit(&sta, clogFrm, clogLen, dummyConf, sizeof(dummyConf), &dummyLen, 1u) == kSaeRxAntiClog);
        assert(sta.antiClogLen == 8u);

        // 4b. Commit exchange (STA sends commit with token -> AP sends commit -> both derive identical PMK/PMKID)
        uint8_t staCommit[256], apCommit[256];
        assert(saeBuildCommitFrame(nullptr, staCommit, sizeof(staCommit), 2u) == 0u);
        assert(saeBuildCommitFrame(&sta, nullptr, sizeof(staCommit), 2u) == 0u);
        if (useH2e) {
            assert(saeBuildCommitFrame(&sta, staCommit, 138u, 2u) == 0u); // cap == 138 must be rejected for 139B H2E frame
        }
        uint32_t staCommitLen = saeBuildCommitFrame(&sta, staCommit, sizeof(staCommit), 2u);
        uint32_t apCommitLen  = saeBuildCommitFrame(&ap,  apCommit,  sizeof(apCommit),  2u);
        assert(apCommitLen == 128u);
        if (useH2e) {
            // IEEE 802.11-2020 §12.4.7.4: H2E Anti-Clogging Container IE (255, len=9, ext=93, tok[0..7]) follows Scalar+Element
            assert(staCommitLen == 139u);
            assert(staCommit[128] == 255u && staCommit[129] == 9u && staCommit[130] == 93u);
            for (int i = 0; i < 8; ++i) assert(staCommit[131 + i] == uint8_t(0xc0 + i));
        } else {
            // H&P places raw Anti-Clogging Token immediately after group at offset 32..39
            assert(staCommitLen == 136u);
            for (int i = 0; i < 8; ++i) assert(staCommit[32 + i] == uint8_t(0xc0 + i));
        }

        // Strip STA's anti-clog token for simulated AP parsing (AP checks & strips token before commit parse)
        uint8_t staCommitClean[256];
        sta.antiClogLen = 0u;
        uint32_t staCleanLen = saeBuildCommitFrame(&sta, staCommitClean, sizeof(staCommitClean), 2u);
        assert(staCleanLen == 128u);

        uint8_t staConfirm[64], apConfirm[64];
        uint32_t staConfLen = 0u, apConfLen = 0u;
        assert(saeProcessPeerCommit(&sta, apCommit, apCommitLen, staConfirm, sizeof(staConfirm), &staConfLen, 3u) == kSaeRxCommitOk);
        assert(saeProcessPeerCommit(&ap,  staCommitClean, staCleanLen, apConfirm, sizeof(apConfirm), &apConfLen, 3u) == kSaeRxCommitOk);
        assert(staConfLen == 64u && apConfLen == 64u);
        assert(memcmp(sta.kck, ap.kck, 32u) == 0);
        assert(memcmp(sta.pmk, ap.pmk, 32u) == 0);
        assert(memcmp(sta.pmkid, ap.pmkid, 16u) == 0);

        // 4c. Confirm exchange
        assert(saeProcessPeerConfirm(&sta, apConfirm, apConfLen) == kSaeRxConfirmOk);
        assert(saeProcessPeerConfirm(&ap, staConfirm, staConfLen) == kSaeRxConfirmOk);
        assert(sta.confirmed && ap.confirmed);

        // 4d. Wrong passphrase MUST fail Confirm verification!
        SaeSession badSta;
        assert(saeInit(&badSta, staMac, apMac, ssid, 12u, badPass, 16u, useH2e, entSta));
        uint8_t badConf[64]; uint32_t badConfLen = 0u;
        assert(saeProcessPeerCommit(&badSta, apCommit, apCommitLen, badConf, sizeof(badConf), &badConfLen, 4u) == kSaeRxCommitOk);
        assert(saeProcessPeerConfirm(&badSta, apConfirm, apConfLen) == kSaeRxFailed);

        // 5. Full WPA3-SAE SHA-256 4-Way Handshake + GTK + IGTK (BIP-CMAC-128) extraction + WMI key install
        {
            uint8_t anonce[32], snonce[32];
            for (int i = 0; i < 32; ++i) { anonce[i] = uint8_t(0x30 + i); snonce[i] = uint8_t(0x70 + i); }
            Wpa2Session w3;
            wpa2InitSession(&w3, staMac, apMac, sta.pmk, snonce, kRsnCipherCcmp, kRsnAkmSae, true, useH2e);
            assert(w3.useSha256 && w3.pmfEnabled && w3.h2eEnabled == useH2e);

            uint8_t m1[113] = {};
            memcpy(m1, staMac, 6u); memcpy(m1 + 6u, apMac, 6u); wrBe16(m1 + 12u, 0x888eu);
            m1[14] = 2u; m1[15] = 3u; wrBe16(m1 + 16u, 95u);
            m1[18] = 2u; wrBe16(m1 + 19u, 0x0088u); wrBe16(m1 + 21u, 16u); m1[30] = 1u; // ver=0 (SAE!)
            memcpy(m1 + 31u, anonce, 32u);

            uint8_t reply[256] = {}, scratch[512] = {};
            EapolAction a1 = wpa2ProcessEapol(&w3, m1, sizeof(m1), reply, sizeof(reply), scratch);
            // M2 carries the 28-byte PMF RSN IE and, for H2E, a 3-byte RSNXE.
            assert(a1.sendReply && a1.replyLen == (useH2e ? 144u : 141u) && !a1.micFailed);

            uint8_t apPtk[48] = {};
            deriveWpa3Ptk(ap.pmk, apMac, staMac, anonce, snonce, apPtk);
            assert(memcmp(w3.tptk, apPtk, 48u) == 0 && !w3.hasPtk);   // proven by message 3

            // M3 encrypted Key Data containing BOTH GTK KDE (24B) + IGTK KDE (30B) + padding -> 56B plain -> 64B wrapped
            uint8_t plain[56] = {};
            plain[0] = 0xdd; plain[1] = 22; plain[2] = 0x00; plain[3] = 0x0f; plain[4] = 0xac; plain[5] = 0x01;
            plain[6] = 0x01; plain[7] = 0x00;
            for (int i = 0; i < 16; ++i) plain[8 + i] = uint8_t(0x41 + i);
            plain[24] = 0xdd; plain[25] = 28; plain[26] = 0x00; plain[27] = 0x0f; plain[28] = 0xac; plain[29] = 0x09;
            plain[30] = 0x04; plain[31] = 0x00; // IGTK keyId = 4
            for (int i = 0; i < 6; ++i)  plain[32 + i] = uint8_t(0x10 + i); // IPN
            for (int i = 0; i < 16; ++i) plain[38 + i] = uint8_t(0x81 + i); // IGTK
            plain[54] = 0xdd; plain[55] = 0x00;

            uint8_t m3[113 + 64] = {};
            memcpy(m3, staMac, 6u); memcpy(m3 + 6u, apMac, 6u); wrBe16(m3 + 12u, 0x888eu);
            m3[14] = 2u; m3[15] = 3u; wrBe16(m3 + 16u, 95u + 64u);
            m3[18] = 2u; wrBe16(m3 + 19u, 0x13c8u); wrBe16(m3 + 21u, 16u); m3[30] = 2u; // ver=0 + Pairwise|Install|Ack|Mic|Secure|EncData
            memcpy(m3 + 31u, anonce, 32u);
            wrBe16(m3 + 111u, 64u);
            assert(aesKeyWrap(apPtk + 16u, plain, sizeof(plain), m3 + 113u));
            uint8_t mic3[16];
            aes128Cmac(apPtk, m3 + 14u, sizeof(m3) - 14u, mic3);
            memcpy(m3 + 95u, mic3, 16u);
            m3[95] ^= 1u;
            auto bad = wpa2ProcessEapol(&w3, m3, sizeof(m3), reply, sizeof(reply), scratch);
            assert(bad.micFailed && !bad.sendReply && !bad.installPtk && !bad.installGtk && !bad.installIgtk);
            m3[95] ^= 1u;

            EapolAction a3 = wpa2ProcessEapol(&w3, m3, sizeof(m3), reply, sizeof(reply), scratch);
            assert(a3.sendReply && a3.replyLen == 113u && a3.installPtk && a3.installGtk && a3.installIgtk && a3.completed);
            assert(w3.igtkKeyIdx == 4u && w3.igtk[0] == 0x81u && w3.igtk[15] == 0x90u && w3.igtkIpn[0] == 0x10u);

            uint8_t wmiIgtk[160] = {};
            uint32_t wlen = buildWmiVdevInstallKeyCmd(wmiIgtk, sizeof(wmiIgtk), 0u, apMac, 4u,
                                                      kWmiKeyGroup, kWmiCipherAesCmac, w3.igtk, 16u, w3.igtkIpn);
            assert(wlen == 0x6cu + 16u && opd2515_wmi::rdLe32(wmiIgtk + 0x18u) == kWmiCipherAesCmac);
        }
    }

    // 6. PMF Protected Robust Mgmt frames (49B Protected ADDBA Resp per stock seq=1628, 44B SA Query Resp, 42B Deauth)
    uint8_t protAddba[56] = {};
    uint32_t paLen = buildAddbaRespFrame(protAddba, sizeof(protAddba), apMac, staMac, apMac,
                                         10u, 3u, 0u, 0u, 64u, false, 0u, true);
    assert(paLen == 49u && protAddba[0] == 0xd0u && protAddba[1] == 0x40u && protAddba[32] == 0x03u && protAddba[33] == 0x01u);

    uint8_t protAddbaReq[49] = {};
    protAddbaReq[0] = 0xd0u; protAddbaReq[1] = 0x40u;
    protAddbaReq[32] = 0x03u; protAddbaReq[33] = 0x00u; protAddbaReq[34] = 5u;
    opd2515_wpa2::wrLe16(protAddbaReq + 35u, static_cast<uint16_t>((64u << 6) | (2u << 2) | 0x0002u));
    opd2515_wpa2::wrLe16(protAddbaReq + 39u, static_cast<uint16_t>(7u << 4));
    auto pr = parseAddbaReqFrame(protAddbaReq, sizeof(protAddbaReq));
    assert(pr.valid && pr.dialogToken == 5u && pr.tid == 2u && pr.bufSize == 64u && pr.ssn == 7u);

    uint8_t saqReq[44] = {};
    saqReq[0] = 0xd0u; saqReq[1] = 0x40u; saqReq[32] = 0x08u; saqReq[33] = 0x00u; saqReq[34] = 0xab; saqReq[35] = 0xcd;
    uint8_t saqTid[2] = {};
    assert(parseSaQueryReqFrame(saqReq, sizeof(saqReq), saqTid) && saqTid[0] == 0xab && saqTid[1] == 0xcd);
    uint8_t saqResp[48] = {};
    assert(buildSaQueryRespFrame(saqResp, sizeof(saqResp), apMac, staMac, apMac, 11u, saqTid, true) == 44u);
    assert(saqResp[1] == 0x40u && saqResp[32] == 0x08u && saqResp[33] == 0x01u && saqResp[34] == 0xab && saqResp[35] == 0xcd);

    uint8_t protDeauth[48] = {};
    assert(buildDeauthFrame(protDeauth, sizeof(protDeauth), staMac, apMac, 3u, 12u, true) == 42u);
    assert(protDeauth[1] == 0x40u && opd2515_wpa2::rdLe16(protDeauth + 32u) == 3u);

    // 7. parseApSecurity + AssocReq (SAE+PMF+H2E+HE160) + HE160 WMI VDEV_START (seq=584) & PEER_ASSOC (seq=861)
    const uint8_t wpa3He160Ies[] = {
        // RSN IE: CCMP group, CCMP pairwise, AKM=SAE(8), Cap=MFPC|MFPR(0x00c0)
        48u, 20u, 1u, 0u, 0x00,0x0f,0xac,0x04, 1u,0u, 0x00,0x0f,0xac,0x04, 1u,0u, 0x00,0x0f,0xac,0x08, 0xc0u,0x00u,
        // RSNXE: H2E bit 5 (0x20)
        244u, 1u, 0x20u,
        // VHT Cap + VHT Op (80MHz)
        191u, 12u, 0xf4,0x01,0xc0,0x31, 0xfa,0xff,0x0c,0x03, 0xfa,0xff,0x0c,0x03,
        192u, 5u, 1u, 42u, 50u, 0xfc, 0xff,
        // HE Capabilities (ID 255 ext 35, PHY byte0 = 0x0e -> 160 MHz bit 3 set, B55 PPE_THRESHOLD_PRESENT set!)
        255u, 22u, 35u,  0x01,0x00,0x08,0x1a,0x44,0x10,  0x0e,0x60,0x02,0x92,0x6e,0x12,0xaf,0x10,0x00,0x0c,0x00,  0xfa,0xff,0xfa,0xff,
        // HE Operation (ID 255 ext 36, params=0x003ff4, BSS Color=7)
        255u, 7u, 36u,   0xf4,0x3f,0x00,0x07, 0xfc,0xff,
    };
    auto sec = parseApSecurity(wpa3He160Ies, sizeof(wpa3He160Ies));
    assert(sec.hasRsn && sec.hasAkmSae && !sec.hasAkmPsk && sec.mfpc && sec.mfpr && sec.hasH2e &&
           sec.hasVht80 && sec.hasHe && sec.hasHe160 && sec.hasHeCap && sec.hasHeOp);
    assert(sec.heOps == 0x07003ff4u);
    assert(sec.heMacCap0 == 0x1a080001u && sec.heMacCap1 == 0x1044u);
    assert(sec.hePhyCap[0] == 0x9202600eu && sec.hePhyCap[1] == 0x10af126eu && sec.hePhyCap[2] == 0x00000c00u);

    // IEEE 802.11 RSN AKM suite 00-0F-AC:1 is WPA/WPA2 802.1X/EAP. This is the
    // authoritative AKM value used by enterprise SSIDs such as Inspire Creativity.
    const uint8_t wpa2EnterpriseIes[] = {
        48u, 20u, 1u, 0u, 0x00,0x0f,0xac,0x04, 1u,0u, 0x00,0x0f,0xac,0x04,
        1u,0u, 0x00,0x0f,0xac,0x01, 0x00u,0x00u,
    };
    auto entSec = parseApSecurity(wpa2EnterpriseIes, sizeof(wpa2EnterpriseIes));
    assert(entSec.hasRsn && entSec.hasAkmEap && !entSec.hasAkmPsk && !entSec.hasAkmSae);
    uint8_t assocEnterprise[256] = {};
    uint32_t entLen = buildAssocReqFrame(assocEnterprise, sizeof(assocEnterprise), staMac, apMac,
                                        ssid, 12u, true, true, 5u, kRsnCipherCcmp,
                                        false, kRsnAkmEap, false, false, false, false);
    assert(entLen >= 80u && entLen < 224u);
    bool foundEapAkm = false;
    for (uint32_t o = 28u; o + 2u <= entLen; ) {
        uint8_t tag = assocEnterprise[o], elen = assocEnterprise[o + 1u];
        if (tag == 48u && elen >= 20u) {
            // RSN AKM suite starts after version(2)+group(4)+pairwise count(2)+pairwise(4)+AKM count(2)
            const uint8_t *akm = assocEnterprise + o + 2u + 14u;
            if (akm[0] == 0x00u && akm[1] == 0x0fu && akm[2] == 0xacu && akm[3] == kRsnAkmEap)
                foundEapAkm = true;
        }
        o += 2u + elen;
    }
    assert(foundEapAkm);
    // WCN7750 WMI auth enum from qca_cld3 disassembly/CLO fw-api:
    // RSNA/EAP=0x06 and RSNA_PSK=0x0b.
    assert(kWmiAuthWpa2Eap == 0x06u && kWmiAuthWpa2Psk == 0x0bu);
    uint8_t paEap[512] = {};
    assert(buildWmiPeerAssocCmd(paEap, sizeof(paEap), 0u, apMac, 4u, 0x0431u,
                                true, true, true, false, false, false, false,
                                0u, nullptr, kWmiAuthWpa2Eap) > 0u);
    assert(opd2515_wmi::rdLe32(paEap + 0x0acu) == kWmiAuthWpa2Eap);

    uint8_t eapStart[20] = {};
    eapStart[12] = 0x88; eapStart[13] = 0x8e; eapStart[15] = kEapolTypeStart;
    assert(isEapolFrame(eapStart, sizeof(eapStart)) && eapolType(eapStart, sizeof(eapStart)) == kEapolTypeStart);
    assert(isEapSupplicantFrame(eapStart, sizeof(eapStart)));
    uint8_t eapKey[20] = {};
    eapKey[12] = 0x88; eapKey[13] = 0x8e; eapKey[15] = kEapolTypeKey;
    assert(isEapolFrame(eapKey, sizeof(eapKey)) && !isEapSupplicantFrame(eapKey, sizeof(eapKey)));
    uint8_t nonEapol[20] = {};
    assert(!isEapolFrame(nonEapol, sizeof(nonEapol)) && eapolType(nonEapol, sizeof(nonEapol)) == 0xff);
    // Round-2 TX gate: only enterprise + KEYS + supplicant EAP is allowed.
    // EAPOL-Key (supplicant=false), personal PSK, and non-KEYS states reject.
    assert(enterpriseUserspaceEapolTxAllowed(true, true, true));
    assert(!enterpriseUserspaceEapolTxAllowed(true, true, false)); // EAPOL-Key
    assert(!enterpriseUserspaceEapolTxAllowed(false, true, true)); // personal session
    assert(!enterpriseUserspaceEapolTxAllowed(true, false, true)); // already UP / not KEYS
    assert(!enterpriseUserspaceEapolTxAllowed(false, false, false));
    static_assert(sizeof(Apple80211CipherKey) == 0x94u, "MSK descriptor ABI");
    static_assert(__builtin_offsetof(Apple80211CipherKey, key_length) == 4u, "MSK length offset");
    static_assert(__builtin_offsetof(Apple80211CipherKey, key) == 16u, "MSK key offset");
    // Reverse-engineered from macOS 27 eapolclient's AUTH_UPPER acceptance
    // branch; the live WPA2-Enterprise join required 0x80 to pass that gate.
    assert(kAuthUpperWpa2Enterprise == 0x0080u);
    assert((kAuthUpperEapFamilyMask & kAuthUpperWpa2Enterprise) != 0u);
    assert(kAuthUpperWpa2Psk == 0x0010u && kAuthUpperWpa3Sae == 0x0040u);
    assert(enterpriseRsnCapForPmf(false, false) == 0x000cu);
    assert(enterpriseRsnCapForPmf(true, false) == 0x008cu);
    assert(enterpriseRsnCapForPmf(true, true) == 0x00ccu);

    uint8_t assocHe160[256] = {};
    uint32_t aLen = buildAssocReqFrame(assocHe160, sizeof(assocHe160), staMac, apMac, ssid, 12u,
                                       true, true, 5u, kRsnCipherCcmp, true, kRsnAkmSae, true, true, true, true);
    assert(aLen > 140u && aLen < 224u);
    // Verify IEEE 802.11ax Table 9-322c HE Capabilities IE bits in AssocReq (LDPC B13=1, 1xLTF+0.8GI B14=1,
    // no Punctured Preamble RX B8..11, no Doppler RX B21, no SU/MU Beamformer, SU Beamformee B32=1)
    bool foundHeIe = false;
    for (uint32_t o = 28u; o + 2u <= aLen; ) {
        uint8_t tag = assocHe160[o], elen = assocHe160[o + 1u];
        assert(o + 2u + elen <= aLen);
        if (tag == 255u && elen >= 22u && assocHe160[o + 2u] == 35u) {
            const uint8_t *phy = assocHe160 + o + 9u;
            assert(phy[0] == 0x0cu);             // 40/80/160 MHz 5 GHz
            assert((phy[1] & 0x20u) == 0x20u);   // B13: LDPC Coding in Payload
            assert((phy[1] & 0x40u) == 0x40u);   // B14: HE SU PPDU 1x HE-LTF + 0.8 us GI
            assert((phy[1] & 0x0fu) == 0x00u);   // B8..B11: no Punctured Preamble RX
            assert((phy[2] & 0x20u) == 0x00u);   // B21: no Doppler RX
            assert((phy[3] & 0x80u) == 0x00u);   // B31: not SU Beamformer
            assert((phy[4] & 0x03u) == 0x01u);   // B32: SU Beamformee=1, B33: MU Beamformer=0
            foundHeIe = true;
        }
        o += 2u + elen;
    }
    assert(foundHeIe);

    // HE160 center freqs & stock seq=584 VDEV_START (5280 / cf1=5290 / cf2=5250 / mode=20)
    assert(kWmiPhyMode11axHe20 == 16u && kWmiPhyMode11axHe40 == 17u &&
           kWmiPhyMode11axHe80 == 18u && kWmiPhyMode11axHe160 == 20u &&
           kWmiPhyMode11axHe20_2g == 21u && kWmiPhyMode11axHe40_2g == 22u);
    assert(he160CenterFreqMhz(5180u) == 5250u && he160CenterFreqMhz(5280u) == 5250u);
    assert(he160CenterFreqMhz(5500u) == 5570u && he160CenterFreqMhz(5745u) == 0u);
    uint8_t vs160[0xc0] = {};
    assert(buildWmiVdevStartCmd(vs160, 0u, 5280u, kWmiPhyMode11axHe160, ssid, 12u, 100u, 0u, 5290u, 5250u,
                                sec.heOps, true) == 0xc0u);
    assert(opd2515_wmi::rdLe32(vs160 + 0x14u) == 0x0000000au); // LDPC_RX_ENABLED | PMF_ENABLED
    assert(opd2515_wmi::rdLe32(vs160 + 0x54u) == 0x07003ff4u); // he_ops (BSS color 7)
    assert(opd2515_wmi::rdLe32(vs160 + 0x90u) == 5280u);
    assert(opd2515_wmi::rdLe32(vs160 + 0x94u) == 5290u);
    assert(opd2515_wmi::rdLe32(vs160 + 0x98u) == 5250u);
    assert(opd2515_wmi::rdLe32(vs160 + 0x9cu) == (kWmiPhyMode11axHe160 | 0x00021800u));

    // 2.4 GHz HE20 VDEV_START & PEER_ASSOC (WPSS phyrf_caldb_v3.c:6365 requires MODE_11AX_HE20_2G=21,
    // because FW 5G/6G phymode mask 0x7f1fc751 has bit16=1 for MODE_11AX_HE20 and bit21=0 for 2G)
    constexpr uint64_t kWpss5g6gMask = 0x000000007f1fc751ULL;
    assert((kWpss5g6gMask & (1ULL << kWmiPhyMode11axHe20)) != 0u);
    assert((kWpss5g6gMask & (1ULL << kWmiPhyMode11axHe20_2g)) == 0u);
    uint8_t vs2gHe[0xc0] = {}, vs2gNorm[0xc0] = {};
    const uint8_t ssid2g[] = "CMCC-mmhr";
    assert(buildWmiVdevStartCmd(vs2gHe, 0u, 2462u, kWmiPhyMode11axHe20_2g, ssid2g, 9u, 100u, 0u, 0u, 0u,
                                0x3d003ff4u, false) == 0xc0u);
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x54u) == 0x3d003ff4u);
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x90u) == 2462u);
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x94u) == 2462u);
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x98u) == 0u);
    // 2.4G HE20: mode=21 (bit21=0 in 5G/6G mask), ALLOW_HT|ALLOW_HE (0x00020800), NO ALLOW_VHT (0x1000)
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x9cu) == (kWmiPhyMode11axHe20_2g | 0x00020800u));
    // Defensive normalization: passing 5G MODE_11AX_HE20(16) on 2.4 GHz must auto-map to 21
    assert(buildWmiVdevStartCmd(vs2gNorm, 0u, 2462u, kWmiPhyMode11axHe20, ssid2g, 9u, 100u, 0u, 0u, 0u,
                                0x3d003ff4u, false) == 0xc0u);
    assert(opd2515_wmi::rdLe32(vs2gNorm + 0x9cu) == (kWmiPhyMode11axHe20_2g | 0x00020800u));

    uint8_t pa2gHe[512] = {}, pa5gHe20[512] = {};
    PeerHeCap he2gCap = { 0x1a080001u, 0x1044u, { 0x920e2000u, 0x08af096fu, 0u } };
    uint32_t p2gLen = buildWmiPeerAssocCmd(pa2gHe, sizeof(pa2gHe), 0u, apMac, 4u, 0x0431u,
                                           false, true, true, false, false, true, false, 0x3d003ff4u, &he2gCap);
    assert(p2gLen == 0x190u + 12u + 16u + 12u);
    assert(opd2515_wmi::rdLe32(pa2gHe + 0x3cu) == kWmiPhyMode11axHe20_2g);
    assert((opd2515_wmi::rdLe32(pa2gHe + 0x18u) & kPeerFlagHe) == kPeerFlagHe);
    assert((opd2515_wmi::rdLe32(pa2gHe + 0x18u) & (kPeerFlagVht | kPeerFlag80MhzVht | kPeerFlag160Mhz)) == 0u);
    assert(opd2515_wmi::rdLe32(pa2gHe + 0x104u) == 0x0cu); // cck_tx | cck_rx on 2.4 GHz
    assert(buildWmiPeerAssocCmd(pa5gHe20, sizeof(pa5gHe20), 0u, apMac, 4u, 0x0431u,
                                true, true, true, false, false, true, false, sec.heOps, &he2gCap) > 0u);
    assert(opd2515_wmi::rdLe32(pa5gHe20 + 0x3cu) == kWmiPhyMode11axHe20);

    // WMI_PEER_ASSOC HE160 + PMF (matching stock seq=861 fixed offsets +0x7c..+0x94 & 2 x TLV 0x0285)
    uint8_t pa160[512] = {};
    PeerHeCap parsedHe = { sec.heMacCap0, sec.heMacCap1, { sec.hePhyCap[0], sec.hePhyCap[1], sec.hePhyCap[2] } };
    uint32_t p160Len = buildWmiPeerAssocCmd(pa160, sizeof(pa160), 0u, apMac, 3u, 0x0431u,
                                            true, true, true, true, true, true, true, sec.heOps, &parsedHe);
    assert(p160Len == 0x190u + 8u + 16u + 24u);
    auto tlvs = walkTlvs(pa160, p160Len);
    assert(tlvs.size() == 9u && tlvs[4] == std::make_pair(kTlvArrayStruc, uint16_t(24u)));
    uint32_t pf160 = opd2515_wmi::rdLe32(pa160 + 0x18u);
    assert((pf160 & (kPeerFlagPmf | kPeerFlagHe | kPeerFlag160Mhz)) == (kPeerFlagPmf | kPeerFlagHe | kPeerFlag160Mhz));
    assert(opd2515_wmi::rdLe32(pa160 + 0x3cu) == kWmiPhyMode11axHe160);
    assert(opd2515_wmi::rdLe32(pa160 + 0x7cu) == 0x1a080001u);
    assert(opd2515_wmi::rdLe32(pa160 + 0x80u) == 0x07003ff4u);
    assert(opd2515_wmi::rdLe32(pa160 + 0x84u) == 0x9202600cu); // 5G 40/80/160 width intersected (0x0e & 0x0c)
    assert(opd2515_wmi::rdLe32(pa160 + 0x88u) == 0x102f126eu); // B55 PPE_THRESHOLD_PRESENT stripped
    assert(opd2515_wmi::rdLe32(pa160 + 0x8cu) == 0x00000c00u);
    assert(opd2515_wmi::rdLe32(pa160 + 0x90u) == 2u);
    assert(opd2515_wmi::rdLe32(pa160 + 0x94u) == 0x00001044u);

    // Independent WMI_PEER_HE (0x400) vs WMI_PEER_PMF (0x08000000) check (catches bit-swap regressions)
    uint8_t paVhtPmf[512] = {}, paHeNoPmf[512] = {};
    assert(buildWmiPeerAssocCmd(paVhtPmf, sizeof(paVhtPmf), 0u, apMac, 3u, 0x0431u,
                                true, true, true, true, true, false, false) > 0u);
    uint32_t pfVhtPmf = opd2515_wmi::rdLe32(paVhtPmf + 0x18u);
    assert((pfVhtPmf & 0x08000000u) == 0x08000000u); // WMI_PEER_PMF set
    assert((pfVhtPmf & 0x00000400u) == 0u);          // WMI_PEER_HE clear
    assert(buildWmiPeerAssocCmd(paHeNoPmf, sizeof(paHeNoPmf), 0u, apMac, 3u, 0x0431u,
                                true, true, true, true, false, true, false, sec.heOps, &parsedHe) > 0u);
    uint32_t pfHeNoPmf = opd2515_wmi::rdLe32(paHeNoPmf + 0x18u);
    assert((pfHeNoPmf & 0x00000400u) == 0x00000400u); // WMI_PEER_HE set
    assert((pfHeNoPmf & 0x08000000u) == 0u);          // WMI_PEER_PMF clear
    assert(opd2515_wmi::rdLe32(paHeNoPmf + 0x3cu) == kWmiPhyMode11axHe80);
    assert((opd2515_wmi::rdLe32(paHeNoPmf + 0x84u) & 0xffu) == 0x04u); // 80 MHz only (not 160 MHz)

    // 8. Apple Instant Hotspot 5 GHz wpa3-transition: Apple Vendor IE 00:17:f2 + RSN Cap 0x008c + WMI peer_akm=0x0f
    const uint8_t appleHsTransitionIes[] = {
        // RSN IE: CCMP group, CCMP pairwise, AKM=PSK(2) + SAE(8), Cap=0x00bc (MFPC=1, MFPR=0, PTKSA=16, GTKSA=16)
        48u, 24u, 1u, 0u, 0x00,0x0f,0xac,0x04, 1u,0u, 0x00,0x0f,0xac,0x04,
        2u,0u, 0x00,0x0f,0xac,0x02, 0x00,0x0f,0xac,0x08, 0xbcu,0x00u,
        // RSNXE: H2E bit 5 (0x20)
        244u, 1u, 0x20u,
        // Apple Vendor IE (OUI 00:17:f2)
        221u, 9u, 0x00,0x17,0xf2, 0x06,0x01,0x01,0x03,0x01,0x00,
    };
    auto appleSec = parseApSecurity(appleHsTransitionIes, sizeof(appleHsTransitionIes));
    assert(appleSec.hasRsn && appleSec.hasAkmPsk && appleSec.hasAkmSae &&
           appleSec.mfpc && !appleSec.mfpr && appleSec.hasH2e && appleSec.hasAppleIe);
    uint8_t assocApple[256] = {};
    uint32_t alApple = buildAssocReqFrame(assocApple, sizeof(assocApple), staMac, apMac, ssid, 12u,
                                          true, true, 7u, kRsnCipherCcmp, true, kRsnAkmSae,
                                          true, true, true, false, true, 0x02u, 0x008cu);
    assert(alApple > 140u && alApple < 240u);
    bool foundAppleHsIe = false, foundRsn8c = false;
    for (uint32_t o = 28u; o + 2u <= alApple; ) {
        uint8_t tag = assocApple[o], elen = assocApple[o + 1u];
        assert(o + 2u + elen <= alApple);
        if (tag == 48u && elen == 26u) {
            assert(opd2515_wpa2::rdLe16(assocApple + o + 20u) == 0x008cu);
            foundRsn8c = true;
        }
        if (tag == 221u && elen == 11u &&
            assocApple[o + 2u] == 0x00u && assocApple[o + 3u] == 0x17u && assocApple[o + 4u] == 0xf2u &&
            assocApple[o + 5u] == 0x0bu && assocApple[o + 9u] == 0x02u) {
            foundAppleHsIe = true;
        }
        o += 2u + elen;
    }
    assert(foundAppleHsIe && foundRsn8c);
    uint8_t paSae[512] = {};
    assert(buildWmiPeerAssocCmd(paSae, sizeof(paSae), 0u, apMac, 13u, 0x0431u,
                                true, true, true, true, true, true, false, 0u, nullptr, kWmiAuthWpa3Sae) > 0u);
    assert(opd2515_wmi::rdLe32(paSae + 0x0acu) == kWmiAuthWpa3Sae);
    // Verify EAPOL M2 RSN IE echoes rsnCapOverride=0x008c byte-for-byte with AssocReq
    Wpa2Session trSess = {};
    uint8_t trPmk[32] = { 0x42u }, trSn[32] = { 0x24u };
    wpa2InitSession(&trSess, staMac, apMac, trPmk, trSn, kRsnCipherCcmp, kRsnAkmSae, true, true);
    trSess.rsnCapOverride = 0x008cu;
    uint8_t m1Tr[113] = {}, m2Tr[256] = {}, m2Scr[512] = {};
    memcpy(m1Tr + 0u, staMac, 6u);
    memcpy(m1Tr + 6u, apMac, 6u);
    m1Tr[12] = 0x88u; m1Tr[13] = 0x8eu;
    m1Tr[14] = 2u; m1Tr[15] = 3u; m1Tr[17] = 95u; m1Tr[18] = 2u;
    m1Tr[19] = 0x00u; m1Tr[20] = 0x88u; // SAE M1 (ver=0, Pairwise|Ack)
    EapolAction trAct = wpa2ProcessEapol(&trSess, m1Tr, sizeof(m1Tr), m2Tr, sizeof(m2Tr), m2Scr);
    assert(trAct.sendReply && trAct.replyLen == 113u + 28u + 3u);
    assert(m2Tr[113u] == 48u && m2Tr[114u] == 26u);
    assert(opd2515_wpa2::rdLe16(m2Tr + 113u + 20u) == 0x008cu);
    assert(m2Tr[113u + 28u] == 244u && m2Tr[113u + 29u] == 1u && m2Tr[113u + 30u] == 0x20u);
}

static void testDebugHandoff() {
    for (const char *s : {"awdl auto on", "awdl auto off", "awdl auto status"})
        assert(OpdWifiDebugSlot::needsWorker(s));
    for (const char *s : {"awdl auto", "awdl auto on ", "awdl auto  on", "awdl auto status x"})
        assert(!OpdWifiDebugSlot::needsWorker(s));
    for (const char *s : {"ce", "ce direct", "ce dump", "htc noflow", "wmi 0", "dp", "dp dump",
                          "sar", "sar body", "sar turned", "ba", "qstats 3", "pdev 1 2", "vdev 1 2", "reg 1", "country CN",
                          "hwmode 1", "ant 1", "wakeup", "coex 1", "temp", "tsf 0", "stats",
                          "keepalive 20", "diag on", "diag off", "diag 3"})
        assert(OpdWifiDebugSlot::needsWorker(s));
    for (const char *s : {"scan", "join x", "leave", "recover", "awdl psf", "ps on", "sarx", "regcc", "status"})
        assert(!OpdWifiDebugSlot::needsWorker(s));

    OpdWifiDebugSlot slot;
    assert(slot.takeCold(OpdWifiDebugSlot::Serial));
    assert(!slot.takeCold(OpdWifiDebugSlot::Worker));
    slot.publish(OpdWifiDebugSlot::Cold);
    assert(slot.takeCold(OpdWifiDebugSlot::Worker));
    assert(!slot.takeCold(OpdWifiDebugSlot::Serial));
    slot.publish(OpdWifiDebugSlot::Pending);
    assert(!slot.idle() && !slot.takeCold(OpdWifiDebugSlot::Serial));
    assert(slot.takePending(OpdWifiDebugSlot::Executing));
    assert(!slot.takePending(OpdWifiDebugSlot::Worker)); // timeout cannot revoke an executing command
    slot.publish(OpdWifiDebugSlot::Worker);
    assert(slot.idle() && !slot.takeCold(OpdWifiDebugSlot::Serial));
    slot.publish(OpdWifiDebugSlot::Pending);
    assert(slot.takePending(OpdWifiDebugSlot::Worker)); // timeout beat the worker
    assert(slot.idle() && !slot.takePending(OpdWifiDebugSlot::Executing));
}

static void testWifiFirstFault() {
    const OpdFaultLabel labels[] = {"none", "BAR", "alignment"};
    assert(!strcmp(opd_fault_label(labels, 3, 2), "alignment"));
    assert(!strcmp(opd_fault_label(labels, 2, 1), "BAR"));
    assert(!strcmp(opd_fault_label(labels, 2, 2), "unknown"));
    assert(!strcmp(opd_fault_label(labels, 2, UINT32_MAX), "unknown"));
    assert(opd_fault_advance(0, 0, 7) == 0 && opd_fault_advance(0, 1, 7) == 0);
    assert(opd_fault_advance(3, 8, -1) == 3 && opd_fault_advance(3, 8, 0) == 3);
    assert(opd_fault_advance(3, 8, 2) == 5 && opd_fault_advance(3, 8, 100) == 7);
    assert(opd_fault_advance(UINT32_MAX - 2u, UINT32_MAX, 10) == UINT32_MAX - 1u);

    // R01, SMEM 626 L2190 tail. The suffix belongs to the preceding GLINK crash.
    const uint8_t item[] = "PCSS IU: \0 failed";
    char text[64];
    assert(opd_crash_text(text, sizeof(text), item, sizeof(item), true) == 9);
    assert(!strcmp(text, "PCSS IU: "));
    assert(opd_crash_text(text, 4, item, sizeof(item), true) == 3 && !strcmp(text, "PCS"));
    assert(opd_crash_text(text, 1, item, sizeof(item), true) == 0 && !text[0]);
    assert(opd_crash_text(nullptr, 0, nullptr, 0, true) == 0);
    assert(opd_crash_text(text, sizeof(text), item + 9, 7, true) == 0);
    const uint8_t binary[] = {1, 'a', 2, 3, 'b', 127};
    assert(opd_crash_text(text, sizeof(text), binary, sizeof(binary), true) == 3);
    assert(!strcmp(text, "a b"));

    OpdWifiRecorder f = {};
    auto mark = [](uint64_t ms, uint32_t a, uint32_t b = 0) {
        return OpdFaultMark{ms, 0, 0, a, b, 0, 0, 5180, 5745, 0, 1};
    };
    f.note(WF_WMI_SUBMIT, mark(2, 12, 0xa001));
    f.note(opd_scan_milestone(1, 7), mark(3, 12, 0xa001));
    f.note(opd_scan_milestone(8, 7), mark(4, 12, 0xa001));
    f.note(opd_scan_milestone(4, 7), mark(5, 12, 0xa001));
    f.note(opd_scan_milestone(2, 0), mark(6, 12, 0xa001));
    f.note(WF_CACHE_HIT, mark(7, 13)); // new request, no submit
    assert(opd_scan_milestone(2, 1) == WF_ABORTED && opd_scan_milestone(16, 7) == WF_START_FAILED);
    assert(opd_scan_milestone(0, 0) == WF_COUNT);
    f.note(WF_SLAVE, mark(8, 0x106));
    auto ba = mark(9, 5);
    ba.d = 97;
    f.note(WF_ADDBA, ba);
    f.note(WF_MGMT, mark(10, 97, 4));
    f.note(WF_MGMT, mark(11, 98));
    // R02/R03, valid DMA with a dead BAR, followed by another invalid ring.
    auto src = invalidRingHead(4, UINT32_MAX, 2, 128, 2);
    assert(src == RingBar && invalidRingHead(1, 4, 2, 128, 2) == RingDma);
    assert(invalidRingHead(4, 4, 1, 128, 2) == RingSoftware);
    assert(ringFailure(128, 128, 2) == RingRange && ringFailure(3, 128, 2) == RingAlignment);
    f.invalid(12, {WF_REO_RING, 1, src, ringFailure(UINT32_MAX, 128, 2), 4, UINT32_MAX, 2, 128, 2});
    f.invalid(13, {WF_MGMT_RX, 4, RingDma, RingRange, 256, 0, 0, 256, 2});
    const auto &s = f.saved;
    assert(s.rings == 2 && s.ringMs == 12 && s.ring.source == RingBar && s.ring.failure == RingAllOnes);
    assert(s.ring.kind == WF_REO_RING && s.ring.reg == UINT32_MAX && s.ring.dma == 4);
    assert(s.marks[WF_ADDBA_DONE].b == 4 && s.marks[WF_MGMT].a == 98);
    assert(s.marks[WF_COMPLETED].ms == 6 && s.marks[WF_CACHE_HIT].a == 13);
    assert(s.marks[WF_WMI_SUBMIT].a == 12 && s.marks[WF_FOREIGN_CHANNEL].b == 0xa001);
    // R04, retain the two SMP2P stages and the first GET despite retry and polling.
    f.note(WF_FATAL, mark(14, 0x107));
    f.note(WF_RESET, mark(15, 1));
    f.note(WF_GET_POWER, mark(16, 1));
    f.note(WF_GET_POWER, mark(17, 0));
    f.note(WF_FATAL, mark(18, 1));
    f.note(WF_RESULT, mark(19, 1));
    f.note(WF_TIMEOUT, mark(20, 14));
    assert(!f.active && s.epoch == 1 && s.ms == 12);
    assert(s.marks[WF_SLAVE].a == 0x106 && s.marks[WF_FATAL].a == 0x107);
    assert(s.marks[WF_GET_POWER].a == 1 && s.marks[WF_GET_OFF].ms == 17);
    assert(s.marks[WF_GET_POWER].order < s.marks[WF_RESULT].order && !s.marks[WF_TIMEOUT].ms);
    f.note(WF_FATAL, mark(21, 0x107));
    assert(f.active && s.epoch == 2 && s.ms == 21 && !s.rings && !s.marks[WF_GET_POWER].ms);
    assert(s.marks[WF_TIMEOUT].a == 14 && !s.marks[WF_COMPLETED].ms);
    f.note(WF_RESULT, mark(22, 0));
    f.invalid(23, {WF_CE_RX, 2, RingDma, RingRange, 128, 4, 2, 128, 2});
    f.note(WF_SLAVE, mark(24, 0x106));
    f.note(WF_FATAL, mark(25, 0x107));
    f.note(WF_SLAVE, mark(26, 0));
    assert(s.marks[WF_SLAVE].a == 0x106 && s.marks[WF_FATAL].a == 0x107);
}

// en0 and awdl0 output counters after frames pass IONetworkInterface::if_output() and then the driver
// (wifiNetOutput() / awdlOutput()). if_output() adds each frame's length to the byte count, and a packet count
// of 0 because the drivers keep no IONetworkStats; the driver then adds opd_if_output_stat().
static void testIfOutputCountsEachByteOnce() {
    struct IfnetOut { uint64_t packets, bytes, errors; } ifnet = {0u, 0u, 0u};
    auto sendFrame = [&](uint32_t frameLen, bool sent) {
        ifnet.bytes += frameLen; // IONetworkInterface::if_output()
        const OpdIfOutputStat d = opd_if_output_stat(sent);
        ifnet.packets += d.packets;
        ifnet.bytes += d.bytes;
        ifnet.errors += d.errors;
    };
    sendFrame(1514u, true);
    sendFrame(86u, true);
    assert(ifnet.packets == 2u && ifnet.bytes == 1514u + 86u && ifnet.errors == 0u);
    sendFrame(1514u, false); // a dropped frame is an error, not a packet
    assert(ifnet.packets == 2u && ifnet.bytes == 1514u + 86u + 1514u && ifnet.errors == 1u);
}

// en0 and awdl0 input counters after onFlushRx() / onAwdlRx(). The driver strips the 14-byte Ethernet header
// and calls ifnet_input(). Without stats, xnu counts each packet's remaining length; with stats, it counts the
// caller's values. The driver adds nothing afterwards. Each frame is counted once, with its header, as
// IONetworkInterface::inputPacket() counts it.
static void testIfInputCountsEachByteOnce() {
    struct IfnetIn { uint64_t packets, bytes; } ifnet = {0u, 0u};
    // xnu ifnet_input(): the caller's stats, or else each packet's length after the 14-byte header
    auto ifnetInput = [&](const uint32_t *frames, uint32_t n, const OpdIfInputStat *stats) {
        if (stats) {
            ifnet.packets += stats->packets;
            ifnet.bytes += stats->bytes;
            return;
        }
        for (uint32_t i = 0; i < n; ++i) {
            ifnet.packets += 1u;
            ifnet.bytes += frames[i] - 14u;
        }
    };
    auto receive = [&](const uint32_t *frames, uint32_t n) {
        uint32_t frameBytes = 0u;
        for (uint32_t i = 0; i < n; ++i) frameBytes += frames[i];
        const OpdIfInputStat in = opd_if_input_stat(n, frameBytes);
        ifnetInput(frames, n, &in);
    };
    const uint32_t chain[] = {1514u, 86u, 60u};
    receive(chain, 3u);
    assert(ifnet.packets == 3u && ifnet.bytes == 1514u + 86u + 60u);
    const uint32_t one[] = {1514u};
    receive(one, 1u);
    assert(ifnet.packets == 4u && ifnet.bytes == 1514u + 86u + 60u + 1514u);
}

static void testWifiDiagAndVrmAgg() {
    // 1. Multi-client RPMh VRM max-aggregator (BT vs Wi-Fi shared rails: S2D_E0 / S4F_E0 / S4D_E0)
    OpdVrmAggregator agg = {};
    OpdVrmRailSlot *s2d = opd_vrm_agg_find_or_add(&agg, 0x40300u);
    assert(s2d != nullptr && agg.count == 1u);
    assert(opd_vrm_agg_find_or_add(&agg, 0x40300u) == s2d);
    OpdVrmClientVote prev = {};
    uint32_t effMv = 0u, effMode = 0u;
    uint8_t effEn = 0u;

    // BT votes 976 mV first
    assert(opd_vrm_agg_stage(s2d, 1u, 976u, 0u, 1, &prev, &effMv, &effMode, &effEn) == true);
    assert(effMv == 976u && effMode == 0u && effEn == 1u);
    opd_vrm_agg_commit(s2d, effMv, effMode, effEn);

    // Wi-Fi votes 864 mV after -> MUST stay at 976 mV and skip redundant HW write
    assert(opd_vrm_agg_stage(s2d, 0u, 864u, 0u, 1, &prev, &effMv, &effMode, &effEn) == false);
    assert(effMv == 976u && effEn == 1u);

    // Reverse order on S4F_E0: Wi-Fi 1256 mV first, then BT 1304 mV raises it
    OpdVrmRailSlot *s4f = opd_vrm_agg_find_or_add(&agg, 0x40500u);
    assert(opd_vrm_agg_stage(s4f, 0u, 1256u, 4u, 1, &prev, &effMv, &effMode, &effEn) == true);
    assert(effMv == 1256u && effMode == 4u && effEn == 1u);
    opd_vrm_agg_commit(s4f, effMv, effMode, effEn);
    assert(opd_vrm_agg_stage(s4f, 1u, 1304u, 7u, 1, &prev, &effMv, &effMode, &effEn) == true);
    assert(effMv == 1304u && effMode == 7u && effEn == 1u);
    // Simulate HW write failure -> rollback only BT slot, Wi-Fi stays intact
    opd_vrm_agg_rollback(s4f, 1u, &prev);
    opd_vrm_agg_compute(s4f, &effMv, &effMode, &effEn);
    assert(effMv == 1256u && effMode == 4u && effEn == 1u);

    // Commit BT 1304 mV, then BT disables -> Wi-Fi still holds 1256 mV enabled
    assert(opd_vrm_agg_stage(s4f, 1u, 1304u, 7u, 1, &prev, &effMv, &effMode, &effEn) == true);
    opd_vrm_agg_commit(s4f, effMv, effMode, effEn);
    assert(opd_vrm_agg_stage(s4f, 1u, 0u, 0u, 0, &prev, &effMv, &effMode, &effEn) == true);
    assert(effMv == 1256u && effMode == 4u && effEn == 1u);
    opd_vrm_agg_commit(s4f, effMv, effMode, effEn);
    // Wi-Fi disables -> now rail can disable
    assert(opd_vrm_agg_stage(s4f, 0u, 0u, 0u, 0, &prev, &effMv, &effMode, &effEn) == true);
    assert(effEn == 0u);

    // 2. Diag ring wraparound, SSID sanitization & stage names
    OpdWifiDiagRing ring = {};
    assert(std::strcmp(opd_wifi_diag_stage_name(OPD_JSTG_OK), "OK") == 0);
    assert(std::strcmp(opd_wifi_diag_stage_name(OPD_JSTG_EAPOL_TO), "EAPOL_TO") == 0);
    assert(std::strcmp(opd_wifi_diag_stage_name(OPD_JSTG_KEY_INSTALL), "KEY_INST") == 0);
    const char *badSsid = "ZTE_'8AFEC2\"\x01\\";
    for (uint32_t i = 0; i < 12u; ++i) {
        opd_wifi_diag_push(&ring, static_cast<uint8_t>((i == 11u) ? OPD_JSTG_AUTH : OPD_JSTG_OK),
                           static_cast<uint16_t>(i), 5300u, 2u, 1u, 1u,
                           reinterpret_cast<const uint8_t *>(badSsid),
                           static_cast<uint8_t>(std::strlen(badSsid)));
    }
    assert(ring.nextSeq == 12u);
    const OpdWifiJoinEvent &latest = ring.entries[(12u - 1u) % OPD_WIFI_DIAG_HIST_CAP];
    assert(latest.seq == 12u && latest.stage == OPD_JSTG_AUTH && latest.status == 11u);
    assert(std::strcmp(latest.ssid, "ZTE_?8AFEC2???") == 0);

    // 3. Scan-guard watchdog & join generation tracker
    assert(!opd_scan_guard_expired(0u, 1000u, 50000u, 15000u));
    assert(!opd_scan_guard_expired(1u, 1000u, 15999u, 15000u));
    assert(opd_scan_guard_expired(1u, 1000u, 16000u, 15000u));
    assert(!opd_scan_guard_expired(1u, 20000u, 19000u, 15000u)); // wrap/clock skew safe

    OpdJoinGenTracker jt = {};
    uint32_t g1 = opd_join_gen_begin(&jt);
    uint32_t g2 = opd_join_gen_begin(&jt);
    assert(g1 != 0u && g2 != g1);
    assert(!opd_join_gen_complete(&jt, g1)); // stale completion rejected!
    assert(jt.pending == true);
    assert(opd_join_gen_complete(&jt, g2));  // matching completion accepted
    assert(!opd_join_gen_complete(&jt, g2)); // duplicate rejected
    uint32_t g3 = opd_join_gen_begin(&jt);
    assert(opd_join_gen_cancel(&jt) == true);
    assert(!opd_join_gen_complete(&jt, g3));

    // 4. WMM / STA PS / STA Keepalive / DBGLOG_CFG wire builders (stock seq 971, 1429-1437, .ko)
    {
        using namespace opd2515_wmi;
        uint8_t wmm[124] = {};
        assert(buildWmiVdevSetWmmParamsCmd(wmm, 0u) == 124u);
        assert(rdLe32(wmm + 0x00u) == 0x00c70078u && rdLe32(wmm + 0x04u) == 0u);
        const uint32_t wantTxop[4] = { 0u, 0u, 0x5eu, 0x2fu };
        for (uint32_t ac = 0u; ac < 4u; ++ac) {
            const uint32_t off = 0x08u + ac * 0x1cu;
            assert(rdLe32(wmm + off + 0x00u) == 0x00c70018u);
            assert(rdLe32(wmm + off + 0x04u) == 3u && rdLe32(wmm + off + 0x08u) == 7u && rdLe32(wmm + off + 0x0cu) == 2u);
            assert(rdLe32(wmm + off + 0x10u) == wantTxop[ac]);
            assert(rdLe32(wmm + off + 0x14u) == 0u && rdLe32(wmm + off + 0x18u) == 0u);
        }
        assert(rdLe32(wmm + 0x78u) == 0u);

        uint8_t psP[16] = {}, psM[12] = {};
        assert(buildWmiStaPsParamCmd(psP, 0u, 3u, 0xc8u) == 16u);
        assert(rdLe32(psP + 0u) == 0x006d000cu && rdLe32(psP + 4u) == 0u &&
               rdLe32(psP + 8u) == 3u && rdLe32(psP + 12u) == 0xc8u);
        assert(buildWmiStaPsModeCmd(psM, 0u, 1u) == 12u);
        assert(rdLe32(psM + 0u) == 0x006c0008u && rdLe32(psM + 4u) == 0u && rdLe32(psM + 8u) == 1u);

        uint8_t ka[40] = {};
        assert(buildWmiStaKeepaliveCmd(ka, 0u, 1u, 30u) == 40u);
        assert(rdLe32(ka + 0x00u) == 0x007f0010u && rdLe32(ka + 0x04u) == 0u &&
               rdLe32(ka + 0x08u) == 1u && rdLe32(ka + 0x0cu) == 1u && rdLe32(ka + 0x10u) == 30u &&
               rdLe32(ka + 0x14u) == 0x00800010u);
        assert(buildWmiStaKeepaliveCmd(ka, 0u, 99u, 0u) == 40u);
        assert(rdLe32(ka + 0x08u) == 0u && rdLe32(ka + 0x0cu) == 1u && rdLe32(ka + 0x10u) == 0u);

        uint8_t dbg[0x50] = {};
        const uint32_t bm[2] = { 0xffffffffu, 0x1fu };
        assert(buildWmiDbglogCfgCmd(dbg, 5u, 0u, bm, 2u) == 0x50u);
        assert(rdLe32(dbg + 0x00u) == 0x00be0008u && rdLe32(dbg + 0x04u) == 5u && rdLe32(dbg + 0x08u) == 0u);
        assert(rdLe32(dbg + 0x0cu) == 0x00100040u && rdLe32(dbg + 0x10u) == 0xffffffffu && rdLe32(dbg + 0x14u) == 0x1fu);
        assert(rdLe32(dbg + 0x18u) == 0u && rdLe32(dbg + 0x4cu) == 0u);
    }
    // Post-connect commands, stock seq 971 and 1429-1437. No cursor
    // movement until submission, even at the last PS command.
    {
        StaParamWork w{7u, StaParamWork::Wmm};
        const uint32_t params[][2] = {
            {4, 0}, {6, 0}, {3, 200}, {13, 1}, {12, 0}, {0, 0}, {1, 1}, {2, 0}
        };
        uint8_t buf[124];
        for (unsigned i = 0; i < 11; ++i) {
            const uint32_t len = i == 0 ? 124 : i == 1 ? 40 : i == 10 ? 12 : 16;
            assert(w.next(7, true, 0) == len && w.next(7, true, 0) == len);
            const auto cmd = w.encode(buf);
            if (i == 0) assert(cmd == kWmiCmdVdevSetWmmParams);
            else if (i == 1) assert(cmd == kWmiCmdStaKeepalive && rdLe32(buf + 12) == 1 && rdLe32(buf + 16) == 30);
            else if (i == 10) assert(cmd == kWmiCmdStaPowersaveMode && rdLe32(buf + 8) == 1);
            else assert(cmd == kWmiCmdStaPowersaveParam && rdLe32(buf + 8) == params[i - 2][0] &&
                        rdLe32(buf + 12) == params[i - 2][1]);
            auto stale = w;
            assert(!stale.next(8, true, 0));
            w.posted();
        }
        assert(!w.next(7, true, 0));
        assert(w.next(7, true, 2) == 16);
        assert(w.next(7, false, 1) == 12 && w.encode(buf) == kWmiCmdStaPowersaveMode && !rdLe32(buf + 8));
        w.posted();
        assert(!w.next(7, false, 0));
        w = {8, StaParamWork::Keepalive};
        assert(w.next(8, false, 0) == 40);
        w.posted();
        assert(!w.next(8, false, 0));
    }
    // WMI_OFFCHAN_DATA_TX_COMPLETION_EVENTID (0x7009) + AWDL txmode selector (Bug #4)
    {
        uint8_t ev[0x10u] = {};
        wrLe32(ev + 0x00u, makeTlvHdr(0x0282u, 0x0cu));
        wrLe32(ev + 0x04u, 0x4000u | (7u << 5) | 19u);
        wrLe32(ev + 0x08u, 0u);
        wrLe32(ev + 0x0cu, 1u);
        const auto oc = parseWmiTxReports(kWmiEvtOffchanDataTxComp, ev, sizeof(ev), 1u);
        assert(oc.count == 1u && rdLe32(oc.ids) == (0x4000u | (7u << 5) | 19u));
        assert(!rdLe32(oc.status) && !parseWmiTxReports(kWmiEvtOffchanDataTxComp, ev, 8u, 1u).count);
        assert(!parseWmiTxReports(kWmiEvtOffchanDataTxComp, ev, sizeof(ev), 2u).count);

        // Full (txMode, crossChan, isMulticast, hasHwPeer) matrix:
        // auto (0): unicast with HW peer -> TCL RAW on both same-channel (.310 baseline) & cross-channel MCC;
        //           unicast without HW peer yet -> OFFCHAN 0x7009 fallback while peer is created;
        //           multicast/broadcast -> OFFCHAN 0x7009 on both same-channel (#136) & cross-channel MCC.
        assert(!awdlSelectDataTxOffchan(0u, true));                // auto + MCC unicast (default hasHwPeer=true) -> TCL RAW
        assert(!awdlSelectDataTxOffchan(0u, true, false, true));   // explicit MCC unicast + HW peer -> TCL RAW
        assert(awdlSelectDataTxOffchan(0u, true, false, false));   // MCC unicast without HW peer -> OFFCHAN 0x7009
        assert(!awdlSelectDataTxOffchan(0u, false));               // auto + same-ch unicast -> TCL RAW
        assert(!awdlSelectDataTxOffchan(0u, false, false, true));  // explicit same-ch unicast + HW peer -> TCL RAW
        assert(awdlSelectDataTxOffchan(0u, false, false, false));  // same-ch unicast without HW peer -> OFFCHAN 0x7009
        assert(awdlSelectDataTxOffchan(0u, false, true, false));   // auto + same-ch multicast -> OFFCHAN 0x7009
        assert(awdlSelectDataTxOffchan(0u, false, true, true));    // same-ch multicast ignores hasHwPeer -> OFFCHAN 0x7009
        assert(awdlSelectDataTxOffchan(0u, true, true, false));    // auto + MCC multicast -> OFFCHAN 0x7009
        assert(awdlSelectDataTxOffchan(0u, true, true, true));     // MCC multicast ignores hasHwPeer -> OFFCHAN 0x7009
        assert(awdlSelectDataTxOffchan(1u, false, false, true));   // force OFFCHAN
        assert(awdlSelectDataTxOffchan(1u, true, false, true));    // force OFFCHAN on MCC
        assert(!awdlSelectDataTxOffchan(2u, true, false, false));  // force TCL even without HW peer
        assert(!awdlSelectDataTxOffchan(2u, false, true, false));  // force TCL even for multicast

        // AWDL auto-recover vdev1 guard matrix (preserves .310 idle/wedged self-healing at 6 errs,
        // suppresses spurious mid-transfer broadcast-MIF bounces during active healthy AirDrop bursts):
        // 1. Cooldown & explicit lastRecoverMs==0u boot-up contract (<5000ms suppressed, >=5000ms allowed)
        assert(!awdlShouldAutoRecover(30u, 4999u, 0u, false, 0u));
        assert(awdlShouldAutoRecover(6u, 5000u, 0u, false, 0u));
        assert(!awdlShouldAutoRecover(30u, 1000u, 5000u, false, 0u)); // nowMs < lastRecoverMs guard
        assert(!awdlShouldAutoRecover(30u, 9999u, 5000u, false, 0u)); // cooldown < 5000ms
        assert(awdlShouldAutoRecover(6u, 10000u, 5000u, false, 0u));  // cooldown >= 5000ms
        // 2. Idle (.310 baseline): threshold = 6
        assert(!awdlShouldAutoRecover(5u, 20000u, 10000u, false, 0u));
        assert(awdlShouldAutoRecover(6u, 20000u, 10000u, false, 0u));
        // 3. Active healthy data (dataActive=true, tclConsecErr < 8): threshold = 24
        assert(!awdlShouldAutoRecover(6u, 20000u, 10000u, true, 0u));
        assert(!awdlShouldAutoRecover(16u, 20000u, 10000u, true, 0u)); // live Stall #2 rec #3
        assert(!awdlShouldAutoRecover(18u, 20000u, 10000u, true, 7u)); // live Stall #2 rec #4
        assert(!awdlShouldAutoRecover(23u, 20000u, 10000u, true, 0u));
        assert(awdlShouldAutoRecover(24u, 20000u, 10000u, true, 0u));
        // 4. Active wedged TCL data (dataActive=true, tclConsecErr >= 8): fast recovery at threshold = 6
        assert(!awdlShouldAutoRecover(5u, 20000u, 10000u, true, 8u));
        assert(awdlShouldAutoRecover(6u, 20000u, 10000u, true, 8u));
        // 5. Finding 4A: single offline/sparse peer pushing tclConsecErr >= 8 must NOT nuke an active peer
        //    when recent AWDL unicast RX proves vdev 1 data plane is still alive (threshold stays 24).
        assert(!awdlShouldAutoRecover(6u, 20000u, 10000u, true, 12u, true));
        assert(!awdlShouldAutoRecover(23u, 20000u, 10000u, true, 12u, true));
        assert(awdlShouldAutoRecover(24u, 20000u, 10000u, true, 12u, true));
        assert(awdlShouldAutoRecover(6u, 20000u, 10000u, true, 12u, false));

        // 6. Finding 4A: beaconless vdev 1 (WMI_VDEV_TYPE_AP) mandatory init params (E3-verified on WCN7750 .310)
        static_assert(kVdevParamDisableCabq == 0x86u, "QCA fw-api WMI_VDEV_PARAM_DISABLE_CABQ");
        {
            bool sawTxRaw = false, sawRxRaw = false, sawDropUnenc = false, sawDisableCabq = false;
            for (const auto &vp : kAwdlVdevInitParams) {
                if (vp.paramId == kVdevParamTxEncapType && vp.value == 0u) sawTxRaw = true;
                if (vp.paramId == kVdevParamRxDecapType && vp.value == 0u) sawRxRaw = true;
                if (vp.paramId == kVdevParamDropUnencry && vp.value == 0u) sawDropUnenc = true;
                if (vp.paramId == kVdevParamDisableCabq && vp.value == 1u) sawDisableCabq = true;
                // Strictly forbid unsupported .310 FW no-op 0x60 (STA_KICKOUT) and unverified 0x31
                assert(vp.paramId != 0x60u && vp.paramId != 0x31u);
            }
            assert(sawTxRaw && sawRxRaw && sawDropUnenc && sawDisableCabq);
            uint8_t cmd[16] = {};
            uint32_t clen = buildWmiVdevSetParamCmd(cmd, 1u, kVdevParamDisableCabq, 1u);
            assert(clen == 16u);
            assert(rdLe32(cmd + 0x00u) == makeTlvHdr(kTlvVdevSetParamFixed, 0x0cu));
            assert(rdLe32(cmd + 0x04u) == 1u);
            assert(rdLe32(cmd + 0x08u) == 0x86u);
            assert(rdLe32(cmd + 0x0cu) == 1u);
        }

        // 7. Finding 4B: sparse cold peer wake routing via 0x7009 on cross-channel MCC ONLY
        //    (protects .310 SCC ch149/ch149, #136 multicast, and warm/non-sparse Mac mini <-> Pad TCL)
        assert(awdlSelectDataTxOffchan(0u, true, false, true, true));   // MCC + HW peer + sparse cold -> 0x7009 wake
        assert(!awdlSelectDataTxOffchan(0u, true, false, true, false)); // MCC + HW peer + warm/dense -> TCL VHT80
        assert(!awdlSelectDataTxOffchan(0u, false, false, true, true)); // SCC (.310 baseline) -> TCL even if sparse cold
        assert(awdlSelectDataTxOffchan(0u, false, true, true, false));  // SCC multicast (#136) -> 0x7009
        assert(awdlSelectDataTxOffchan(0u, true, true, true, false));   // MCC multicast -> 0x7009
        assert(!awdlSelectDataTxOffchan(2u, true, false, true, true));  // force TCL overrides sparse cold

        // Preserve an immediate request across credit stalls, including
        // a request arriving during a successful or failed publication.
        for (bool pending : {false, true}) {
            for (bool arrival : {false, true}) {
                for (bool sent : {false, true}) {
                    bool immediate = pending;
                    uint64_t last = 10;
                    awdlPostTimed(130, last, [&] {
                        assert(!__atomic_load_n(&immediate, __ATOMIC_RELAXED));
                        if (arrival) __atomic_store_n(&immediate, true, __ATOMIC_RELAXED);
                        return sent;
                    }, pending ? &immediate : nullptr);
                    assert(last == (sent ? 130u : 10u));
                    assert(immediate == (arrival || (pending && !sent)));
                }
            }
        }
        uint64_t lastTsf = 10;
        awdlPostTimed(2010, lastTsf, [] { return false; });
        assert(lastTsf == 10);
        awdlPostTimed(2011, lastTsf, [] { return true; });
        assert(lastTsf == 2011);

        // 8. Finding 4C: rate-limited immediate & AW-aligned MIF during idle cross-channel MCC
        //    (unblocks iPhone -> Pad discovery while protecting en0 coexistence throughput)
        // 8a. Idle cross-channel MCC, en0 idle: immMif >= 250ms, masterSlot >= 450ms, fallback >= 500ms
        assert(!awdlShouldSendMif(true, false, false, false, true, 249u));
        assert(awdlShouldSendMif(true, false, false, false, true, 250u));
        assert(!awdlShouldSendMif(true, false, false, true, false, 449u));
        assert(awdlShouldSendMif(true, false, false, true, false, 450u));
        assert(!awdlShouldSendMif(true, false, false, false, false, 499u));
        assert(awdlShouldSendMif(true, false, false, false, false, 500u));
        // 8b. Idle cross-channel MCC, en0 active: throttled to protect en0 (imm >= 500ms, slot >= 750ms, fallback >= 1000ms)
        assert(!awdlShouldSendMif(true, false, true, false, true, 499u));
        assert(awdlShouldSendMif(true, false, true, false, true, 500u));
        assert(!awdlShouldSendMif(true, false, true, true, false, 749u));
        assert(awdlShouldSendMif(true, false, true, true, false, 750u));
        assert(!awdlShouldSendMif(true, false, true, false, false, 999u));
        assert(awdlShouldSendMif(true, false, true, false, false, 1000u));
        // 8c. Active cross-channel MCC: imm/slot >= 250ms, fallback >= 300ms
        assert(!awdlShouldSendMif(true, true, true, false, true, 249u));
        assert(awdlShouldSendMif(true, true, true, false, true, 250u));
        assert(!awdlShouldSendMif(true, true, true, true, false, 249u));
        assert(awdlShouldSendMif(true, true, true, true, false, 250u));
        assert(!awdlShouldSendMif(true, true, true, false, false, 299u));
        assert(awdlShouldSendMif(true, true, true, false, false, 300u));
        // 8d. Same-channel (.310 baseline): slot >= 80ms, imm >= 120ms, fallback >= 220ms
        assert(!awdlShouldSendMif(false, false, false, true, false, 79u));
        assert(awdlShouldSendMif(false, false, false, true, false, 80u));
        assert(!awdlShouldSendMif(false, false, false, false, true, 119u));
        assert(awdlShouldSendMif(false, false, false, false, true, 120u));
        assert(!awdlShouldSendMif(false, false, false, false, false, 219u));
        assert(awdlShouldSendMif(false, false, false, false, false, 220u));
    }
}

// Run the driver's request handlers and worker queue against a ready, idle radio.
static constexpr uint8_t currentBssid[6] = {2, 1, 2, 3, 4, 5};
extern "C" void opd2515_wifi_get_status(Opd2515WifiStatus *st) {
    *st = {};
    memcpy(st->bssid, currentBssid, sizeof(currentBssid));
}
namespace opd_awdl_watch {
static Receipt receipt{};
uint64_t timestamp();
bool receiptLive() { return receipt.live(); }
static bool parkedLink() { return receipt.paused(); }
template <class Update> static void edit(Update update) { update(receipt); }
}

namespace wifi_queue_test {
using opd2515_wmi::rdLe16;
using opd2515_wmi::wrLe16;
using IOLock = bool;
static IOLock ioctlMutex;
static bool serialLeave;
static void IOLockLock(IOLock *lock) {
    if (serialLeave && lock != &ioctlMutex) assert(ioctlMutex);
    assert(!*lock);
    *lock = true;
}
static void IOLockUnlock(IOLock *lock) { assert(*lock); *lock = false; }
static void wifiEnsureLocks() {}
static bool recoveryActive;
static bool recovering() { return recoveryActive; }
static void opd2515_wifi_set_recovering(bool active) {
    assert(ioctlMutex);
    recoveryActive = active;
}

template <typename Request>
struct WifiQueueFixture {
    opd2515_awdl::AwdlPublished awdlPublished{};
    OpdWifiDebugSlot pendDebug{};
    StaClose staClose{};
    struct { bool pending = false; } pendScan;
    struct { struct { uint32_t nent = 64; } status; } ce2;
    WmiFrameSlots offchanSlots{};
    bool awdlVdevCreated = false, awdlBssPeerCreated = false;
    opd2515_awdl::AwdlHwPeer awdlHwPeers[8] = {};
    RxMgmtPending<2> rxMgmt{};
    uint32_t peerDelTimeoutCnt = 0, vdevStopTimeoutCnt = 0, rxMgmtDropped = 0;
    volatile uint8_t *barVa = nullptr;
    bool awdlVdevUp = true;
    AwdlWmiWait awdlReply{};
    opd2515_awdl::AwdlTarget awdlTarget{};
    bool awdlEnabled = false, awdlVdevStarted = false, awdlDownOwed = false, pendAwdlSleep = false;
    uint64_t awdlRun = 0, awdlLastPsfTxMs = 0;
    uint32_t awdlOperMode = 0, awdlChanSeqCount = 0, awdlChanSeqFreqs[1] = {};
    uint8_t awdlVdevMac[6] = {2, 3};
    unsigned awdlVdevStopTo = 0, m4Slot = 0;
    unsigned awdlMgmtTxConsecErr = 0, awdlRecoverCount = 0;
    uint64_t awdlLastRecoverMs = 0;
    EapolWork eapol{};
    uint64_t stateDeadlineMs = 0;
    Wpa2Session wpa2{};
    OpdWifiDiagRing diagRing{};
    Opd2515WifiNetCallbacks cb{};
    unsigned eapolRxCount = 0, eapolTxCount = 0, connFreqMhz = 0;
    unsigned connBwMhz = 0, connHe = 0, connPmf = 0, connAid = 0;
    uint8_t connAkm = 0, connSsidLen = 0, connSsid[32] = {};
    uint8_t connBssid[6] = {}, eapolReplyBuf[113] = {};
    uint32_t awdlFreqMhz = 5220;
    uint8_t awdlMac[6] = {2, 3}, awdlTxFrameBuf[2048] = {};
    opd2515_awdl::AwdlEngineState awdl{};
    IOLock mutex = false;
    IOLock *lock = &mutex, *txLock = &mutex;
    bool workerStarted = false;
    bool vdevCreated = true, dpReady = true, scanActive = false;
    bool autoInitDone = true, ceReady = true, htcReady = true, wmiEp = true, debugSending = false, debugDrained = false;
    bool dbglogEnabled = false, disableCreditFlow = false;
    HtcWmiLimits wmiLimits{2, 2176, 3512};
    uint32_t wmiTxCredits = 0;
    struct { uint32_t maxPkt = 3520; } ce3;
    bool vdevCreatePosted = false, staPsEnabled = false, staPsAutoEnable = false;
    uint32_t staPsListen = kListenEvery;
    uint8_t pendStaPsOp = 0, macAddr[6] = {2, 1};
    uint32_t vdevPdevId = 0;
    StaParamWork staParams{};
    WmiFrameSlots mgmtSlots{};
    uint8_t wmiTlvBuf[2048] = {};
    Opd2515WifiHwInfo hw{};
    uint8_t httEp = 2;
    uint8_t *mgmtRxRingVa = nullptr;
    uint64_t mgmtRxRingIova = 0xb0142000, mgmtRxHpIova = 0xb0150300, mgmtRxTpIova = 0xb0150340;
    uint32_t *mgmtRxHpVa = nullptr, *mgmtRxTpVa = nullptr;
    uint32_t mgmtRxHp = 254;
    uint32_t mgmtRxReapIdx = 0, mgmtRxAllocIdx = 127, mgmtRxSrngReapCount = 0, mgmtRxSrngOtherLogged = 0;
    bool mgmtRxSrngReady = false;
    bool vdevUp = false, peerCreated = false, vdevStarted = false;
    bool pendDisconnect = false, pendAbortScan = false;
    uint32_t nextConnGen = 0, queuedConnGen = 0, activeConnGen = 0, doneConnGen = 0;
    uint32_t connDoneSeq = 0, staState = OPD_STA_IDLE;
    int lastConnResult = OPD_WIFI_RES_FAIL;
    opd2515_sae::SaeSession sae{};
    uint8_t mgmtFrameBuf[128] = {}, saeConfirmTxBuf[64] = {};
    uint32_t mgmtSeqNum = 0, saeConfirmTxLen = 0;
    volatile uint8_t saeRxState = 0;
    uint16_t awdlStaMhz = 0;
    Request pendConn = {}, activeConnReq = {};
};

static std::string started;
static bool detached();
template <typename Request>
static void wifiDoConnect(const Request &req) {
    assert(!opd2515_wifi_teardown_pending());
    assert(!detached()); // The worker owns the request until this call returns.
    assert(req.ssidLen == 1);
    started.push_back(static_cast<char>(req.ssid[0]));
}

static void queueJoin(uint8_t ssid) {
    assert(opd2515_wifi_req_connect(&ssid, 1, nullptr, nullptr, 0) == 0);
    assert(opd2515_wifi_has_pending_connect());
}

static uint64_t wifiAwdlActionTsf() { return 1000u; }
static bool wifiSendMgmtFrameOnVdev(uint32_t, const uint8_t *, uint32_t, uint32_t, bool, uint16_t *, bool * = nullptr);

static void wifiStopActiveScan(uint32_t) {
    // Inject both requests between the worker's disconnect poll and dequeue.
    opd2515_wifi_req_disconnect();
    queueJoin('D');
}

static bool wifiWaitMgmt(uint32_t, uint32_t);
static bool wifiSendMgmtFrame(const uint8_t *, uint32_t, uint32_t);
static void wmiDrainEvents(unsigned, bool);
static unsigned debugReo, dbgPosts, creditReturn;
static void (*frameCompletion)();
static void dpReapReoStatus() { ++debugReo; }
static unsigned nowMs, drains, creditAt, created, psOff;
static bool testingReadiness, allowCreate, allowRx;
static void (*sleepStep)();
static void IOSleep(unsigned ms) {
    nowMs += ms;
    if (ms == 10 && sleepStep) sleepStep();
}
static uint64_t wifiNowMs() { return nowMs; }
static bool pollFault;
static bool ringFaulted() { return pollFault; }
static unsigned pollsDone, advanced, threads;
static unsigned wifiDrainDp() { return ++pollsDone; }
static void wifiAdvanceEapol() { advanced = pollsDone; }
using thread_t = int *;
static constexpr int KERN_SUCCESS = 0;
static void wifiWorkerLoop() {}
static bool *gTxPublishLock;
static void IOSimpleLockLock(bool *lock) { IOLockLock(lock); }
static void IOSimpleLockUnlock(bool *lock) { IOLockUnlock(lock); }
static unsigned starts, stops, restored;
static bool wifiAwdlStartRadio(uint32_t mhz, bool repair) {
    assert(!*gTxPublishLock && repair && mhz == 5220);
    return true;
}
static void wifiEnsureAwdlHwPeerWorker(const uint8_t *mac) {
    assert(!*gTxPublishLock && mac[5] == 9);
    ++restored;
}
struct ApRuntime;
static const Opd2515WifiApEvents *gApEvents;
static void barWr32(volatile uint8_t *, uint32_t, uint32_t) {}
static ApRuntime *testingAp;
static ApRuntime *apRuntime() { return testingAp; }
static void apPause(ApRuntime &) { assert(false); }
static bool wifiAwdlDoStart(uint32_t) { assert(!*gTxPublishLock); ++starts; return true; }
static constexpr unsigned kAwdlHwMaxPeers = 8;
static constexpr unsigned kOffAwdlReoQdescs = 0, kAwdlReoPeerStride = 0x3000;
static unsigned deletes;
static bool wifiAwdlDeletePeer(unsigned, unsigned);
static bool stopDeferred;
static bool wifiAwdlDoStop(uint32_t = 400, bool = false) { assert(!*gTxPublishLock); ++stops; return !stopDeferred; }
static void wifiAwdlDiscardQueued() {}
static bool wifiAwdlSendAction(uint8_t) { return true; }
static int kernel_thread_start(void (*)(), void *, int **) { ++threads; return KERN_SUCCESS; }
static void thread_deallocate(int *) {}
static void setRingFault(bool fault) { pollFault = fault; }
static void wifiAwdlPublish();
static void wifiAwdlLateReply() { assert(false); }
static int opd2515_wpss_smp2p_power_save(int) { return 0; }
static bool failWake;
static int opd2515_wpss_smp2p_soc_wake(int wake) { return wake && failWake ? -35 : 0; }
static unsigned suspendAnswer, suspendPosts, resumePosts, idleOff;
static bool testingSleep, rejectResume, answerResume;
static unsigned awdlAckAt, ceAt, m4At;
static bool wmiCanPost(unsigned);
static HtcCharge wmiCharge(unsigned);
static bool postAp(uint32_t, const uint8_t *, uint32_t);
static unsigned reoAttempt, cancelReo;
static bool validTicket(uint64_t ticket);
static bool wmiSendCmd(uint32_t cmd, const uint8_t *buf, uint32_t len, uint64_t ticket = 0) {
    if (testingAp) return postAp(cmd, buf, len);
    if (cmd == kWmiCmdPeerMultiReoSetup) {
        assert(ticket);
        ++reoAttempt;
        return validTicket(ticket);
    }
    if (ticket && !validTicket(ticket)) return false;
    if (testingSleep) {
        if (cmd == 0x11001u) ++suspendPosts;
        else {
            assert(cmd == 0x11002u);
            if (rejectResume) return false;
            ++resumePosts;
        }
        return true;
    }
    if (awdlAckAt || ceAt) {
        assert(cmd == kWmiCmdPeerDelete || cmd == kWmiCmdVdevStop ||
               cmd == kWmiCmdPeerCreate || cmd == kWmiCmdVdevStart);
        assert(wmiCanPost(0));
        if (ceAt) ceAt = nowMs + 180;
        return true;
    }
    assert(cmd == kWmiCmdStaPowersaveMode);
    ++psOff;
    return true;
}
static bool wifiPostOrdered(uint32_t, const uint8_t *, uint32_t);
static uint32_t listenSent;
static bool wmiSetVdevParam(uint32_t param, uint32_t value, uint32_t vdev = 0) {
    if (testingAp) {
        if (vdev) return true; // Start the measured burst with two credits at WMM.
        uint8_t buf[16];
        return wifiPostOrdered(kWmiCmdVdevSetParam, buf, buildWmiVdevSetParamCmd(buf, vdev, param, value));
    }
    if (param == kVdevParamListenInterval) listenSent = value;
    return param != kVdevParamRxDecapType || allowRx;
}
static void sm8845_usbcon_printf(const char *, ...);
static unsigned debugInits, debugDumps;
extern "C" bool opd2515_wifi_ensure_mission() { return true; }
static bool wifiInitStaVdev();
static bool wifiRunWmiInitAndVdev() { ++debugInits; return wifiInitStaVdev(); }
static void wifiDumpDpRegs(const char *) { ++debugDumps; }

static constexpr unsigned kOffMgmtRxBufs = 0, kMgmtRxBufStride = 4096;
static bool acceptMgmtRing;
static unsigned thresholdAttempts;
static bool htcSend(uint8_t ep, const uint8_t *msg, uint16_t len) {
    assert(ep == 2 && len == 56 && rdLe32(msg) == 0x020f000b);
    return acceptMgmtRing;
}
static void wifiCleanInvDcache(const void *, uint32_t) {}
static void reportRingFault(OpdRingKind, unsigned, RingSource, unsigned, unsigned, unsigned, unsigned, unsigned) { assert(false); }
static void parseMgmtRxEvent(const uint8_t *, uint32_t len) { assert(len == 4); }

static constexpr unsigned kDpTxCount = 1024;
static unsigned keyPosts, groupReplies;
static const char *lastError;
static void wifiPostStaKey(uint32_t, uint32_t, uint32_t, const uint8_t *, uint32_t, const uint8_t *) { ++keyPosts; }
static void wifiApplyPostConnectParams() { assert(false); }

int wifiTxEthFrame(const uint8_t *, uint32_t len, bool force, uint32_t *slot = nullptr, uint32_t = 0) {
    assert(force && len == 113);
    if (!slot) {
        if (nowMs < 5) return ENOBUFS;
        ++groupReplies;
        return 0;
    }
    assert(!m4At);
    if (nowMs < 5) return ENOBUFS;
    *slot = 7;
    m4At = nowMs;
    return 0;
}

#define OPD2515_WIFI_QUEUE_HOST_TEST
#include "../board/opd2515/package/Opd2515Wifi.cpp"

static void wifiAwdlPublish() {
    assert(!*gTxPublishLock && !gWifi.awdlTarget.ticket() && !opd_awdl_watch::receiptLive());
}

static bool wifiPostOrdered(uint32_t cmd, const uint8_t *buf, uint32_t len) {
    if (testingAp) return wifiPostOrdered(cmd, buf, len, 0);
    if (testingSleep) {
        assert(cmd == 0x4003u && len == 16 && rdLe32(buf + 8) == 0x2c);
        if (!rdLe32(buf + 12)) ++idleOff;
        return true;
    }
    if (testingReadiness && cmd == kWmiCmdPdevSetParam) {
        assert(len == 16 && rdLe32(buf + 8) == 0xf6 && rdLe32(buf + 12) == 1);
        assert(!gWifi.mgmtRxSrngReady);
        ++thresholdAttempts;
        return wifiWaitWmi(len);
    }
    if (cmd == kWmiCmdDbglogCfg) {
        assert(len == 80 && rdLe32(buf + 4) == dbgPosts + 4);
        if (!gWifi.wmiTxCredits) return false;
        --gWifi.wmiTxCredits;
        ++dbgPosts;
        return true;
    }
    if (cmd == kWmiCmdStaKeepalive) return wifiWaitWmi(len);
    assert(cmd == kWmiCmdVdevCreate);
    if (!allowCreate) return false;
    ++created;
    return true;
}

// Same two 2176-byte HTC credits as stockReady in testHtcWireCredits.
// Only an RX drain can return credits or advance the CE3 tail.
static std::vector<uint32_t> apSent;
static bool dropDelete;
static HtcCharge wmiCharge(unsigned n) {
    if (testingAp) return gWifi.wmiLimits.plan(n, 3520, gWifi.wmiTxCredits, false);
    return {drains >= creditAt ? HtcTxResult::Ready : HtcTxResult::Blocked, 1, false};
}
static bool wmiCanPost(unsigned n) {
    if (testingAp) return nowMs >= ceAt && wmiCharge(n).result == HtcTxResult::Ready;
    return ceAt ? nowMs >= ceAt : drains >= creditAt;
}
static bool postAp(uint32_t cmd, const uint8_t *buf, uint32_t len) {
    if (!wmiCanPost(len)) return false;
    if (cmd == 0x7003 || cmd == 0x7007) assert(rdLe32(buf + 4) == 2);
    if (cmd == 0x6005) assert(rdLe32(buf + 12) == 2 && len == 408);
    return wmiCharge(len).publish(gWifi.wmiTxCredits, [&](bool) {
        apSent.push_back(cmd);
        return true;
    });
}

static void drainAp() {
    assert(!gWifi.mutex);
    ++drains;
    auto &a = *testingAp;
    if (gWifi.wmiTxCredits == 0 || nowMs < ceAt) {
        // A previous command completed while waiting. Also reuse the shared encoder.
        memset(gWifi.wmiTlvBuf, 0xa5, sizeof(gWifi.wmiTlvBuf));
        if (apSent.empty()) a.gotVdevDelete = true;
    }
    if (gWifi.wmiTxCredits < 2) assert(gWifi.wmiLimits.giveBack(gWifi.wmiTxCredits, 1));
    if (apSent.empty()) return;
    switch (apSent.back()) {
    case 0x5003: a.startStatus = 0; a.gotStart = true; break;
    case 0x6001: a.peerCreate.status = 0; a.peerCreate.got = true; break;
    case 0x6005: a.peerAssoc.status = 0; a.peerAssoc.got = true; break;
    case 0x5006: a.gotStopped = true; break;
    case 0x6002: a.peerDelete.got = true; break;
    case 0x5002: if (!dropDelete) a.gotVdevDelete = true; break;
    case 0x5009: a.key.status = 0; a.key.got = true; break;
    }
}

static void testApTransport() {
    const auto saved = gWifi;
    ApRuntime ap{};
    testingAp = &ap;
    ap.core.cfg.chan = opd2515_ap::apChannel(5180);
    ap.core.cfg.ssidLen = 1;
    ap.core.cfg.ssid[0] = 'A';
    gWifi.wmiTxCredits = 0;
    assert(apStartVdev(ap));
    assert((apSent == std::vector<uint32_t>{0x5001, 0x6001, 0x5003}));
    apSent.clear();
    gWifi.wmiTxCredits = 2;
    assert(apGoUp(ap));
    assert((apSent == std::vector<uint32_t>{0x500d, 0x7003, 0x7007, 0x5005, 0x5009}));
    apSent.clear();
    std::vector<uint8_t> dma(kOffApReoQdescs + kAwdlReoPeerStride);
    gWifi.hw.dmaVa = dma.data();
    auto &caps = ap.core.clients[0].caps;
    caps.ht = true;
    caps.htMcs[0] = 0x1f; // 5 MCS entries occupy 8 bytes
    assert(apAddClient(ap, 0) && apLetIn(ap, 0));
    assert((apSent == std::vector<uint32_t>{0x6001, 0x6004, 0x6026, 0x6026, 0x6026, 0x6005, 0x5009, 0x6004}));
    for (unsigned delay : {0u, 10u}) {
        apSent.clear();
        nowMs = drains = 0;
        ceAt = delay;
        gWifi.wmiTxCredits = delay ? 2 : 0;
        ap.vdevCreated = ap.started = ap.wentUp = ap.peerCreated = true;
        apDown(ap);
        assert(!ap.stuck && !ap.vdevCreated && nowMs == delay);
        assert((apSent == std::vector<uint32_t>{0x5006, 0x5007, 0x6002, 0x5002}));
    }
    ceAt = 0;
    gWifi.staState = OPD_STA_UP;
    gWifi.staPsAutoEnable = ap.psOff = true;
    apSent.clear();
    apDown(ap);
    assert(gWifi.staPsEnabled && apSent.size() == 10 && apSent[8] == 0x9001 && apSent[9] == 0x5008);
    for (unsigned i = 0; i < 8; ++i) assert(apSent[i] == 0x9002);
    auto &peer = gWifi.awdlHwPeers[0];
    peer.mac[0] = 2;
    peer.mac[1] = 4;
    peer.held = true;
    assert(!peer.inUse && apAddressTaken(peer.mac));
    peer.held = false;
    assert(!apAddressTaken(peer.mac));
    // The pre-post drain reports an old DELETE. The new one must still time out exactly once.
    nowMs = 0;
    gWifi.wmiTxCredits = 0;
    apSent.clear();
    dropDelete = ap.vdevCreated = true;
    apDown(ap);
    apDown(ap);
    assert(ap.stuck && ap.vdevCreated && nowMs == 600 && apSent.size() == 1 && apSent[0] == 0x5002);
    testingAp = nullptr;
    dropDelete = false;
    nowMs = drains = pollsDone = advanced = 0;
    gWifi = saved;
}

static void testMgmtRxSubmission() {
    const auto saved = gWifi;
    std::vector<uint8_t> bufs(128 * kMgmtRxBufStride);
    testingReadiness = true;
    for (bool posted : {true, false}) {
        for (unsigned credit : {UINT32_MAX, 1u}) {
            gWifi = saved;
            uint32_t ring[256] = {}, hp = 254, tp = 2;
            gWifi.hw.dmaVa = bufs.data();
            gWifi.hw.dmaIova = 0xb0400000;
            gWifi.mgmtRxHpVa = &hp;
            gWifi.mgmtRxTpVa = &tp;
            for (unsigned i : {0u, 1u}) {
                auto *buf = bufs.data() + i * kMgmtRxBufStride;
                wrLe16(buf, 12);
                wrLe32(buf + 4, 0x7001);
            }
            acceptMgmtRing = posted;
            drains = thresholdAttempts = nowMs = 0;
            creditAt = credit;
            wifiPostMgmtRxRing(reinterpret_cast<uint8_t *>(ring));
            // The first completion is visible while wifiWaitWmi drains RX.
            assert(gWifi.mgmtRxSrngReapCount == unsigned(posted) && hp == (posted ? 0u : 254u));
            assert(thresholdAttempts == unsigned(posted));
            assert(nowMs == (posted && credit == UINT32_MAX ? 50u : 0u));
            assert(gWifi.mgmtRxSrngReady == (posted && credit == 1));
            tp = 4;
            wifiReapMgmtRxSrng();
            wifiReapMgmtRxSrng();
            assert(gWifi.mgmtRxSrngReapCount == (posted ? 2u : 0u) && hp == (posted ? 2u : 254u));
            assert(!gWifi.mgmtRxSrngOtherLogged);
        }
    }
    testingReadiness = false;
    creditAt = drains = nowMs = 0;
    gWifi = saved;
}

static void testWorkerGates() {
    const auto lock = gWifi.lock;
    for (auto p : {&gWifi.lock, &gWifi.txLock, &gTxPublishLock}) {
        gTxPublishLock = lock;
        *p = nullptr;
        opd2515_wifi_autostart();
        assert(!threads && !gWifi.workerStarted);
        *p = lock;
    }
    opd2515_wifi_autostart();
    opd2515_wifi_autostart();
    assert(threads == 1);
    // The AWDL waits and the main loop must both use the complete poll.
    assert(wifiPollDp() == 1 && advanced == 1);
    assert(wifiPollDp() == 2 && advanced == 2);
    pollFault = true;
    assert(wifiPollDp() == 3 && advanced == 2);
    pollFault = false;
}

static void testJoinDeadline() {
    const auto saved = gWifi;
    for (unsigned cutoff : {8000u, 30000u}) {
        gWifi = saved;
        gWifi.staState = OPD_STA_KEYS;
        gWifi.nextConnGen = gWifi.queuedConnGen = gWifi.activeConnGen = 1;
        gWifi.stateDeadlineMs = cutoff;
        auto &job = gWifi.eapol;
        assert(!wifiJoinTimeoutDue(cutoff - 1) && wifiJoinTimeoutDue(cutoff));
        EapolAction action{};
        action.sendReply = action.installGtk = true;
        action.replyLen = 113;
        job.start(action, 1, gWifi.connBssid, cutoff - 3);
        assert(wifiJoinTimeoutDue(cutoff)); // Group-only work cannot prolong a join.
        job = {};
        action.installGtk = false;
        action.completed = action.installPtk = true;
        nowMs = cutoff - 3;
        m4At = keyPosts = 0;
        job.start(action, 1, gWifi.connBssid, nowMs);
        wifiStepEapol();
        assert(job.phase == EapolWork::M4 && m4At == nowMs);
        gWifi.m4Slot = kDpTxCount; // WBM released M4.
        ++nowMs;
        wifiStepEapol();
        assert(keyPosts == 1);
        job.posted(0, kWmiKeyPairwise, nowMs); // The fixture only counts posts.
        nowMs = cutoff;
        wifiStepEapol();
        assert(job.awaiting(cutoff + 1) && !wifiJoinTimeoutDue(cutoff));
        const auto pending = gWifi;
        opd2515_wifi_req_disconnect();
        assert(wifiJoinTimeoutDue(cutoff));
        gWifi = pending;
        queueJoin('B');
        assert(wifiJoinTimeoutDue(cutoff) && gWifi.pendConn.gen == 2);
        gWifi = pending;
        nowMs = cutoff + 497;
        wifiStepEapol();
        assert(job.awaiting(nowMs) && !gWifi.connDoneSeq);
        ++nowMs; // The original post + 500 ms remains binding.
        wifiStepEapol();
        assert(job.phase == EapolWork::Idle && gWifi.connDoneSeq == 1);
        assert(gWifi.lastConnResult == OPD_WIFI_RES_FAIL && gWifi.pendDisconnect);
    }
    gWifi = saved;
    nowMs = m4At = keyPosts = 0;
}

static void testRekeyOrder() {
    const auto saved = gWifi;
    enum Outcome { Accepted, Rejected, NoCompletion, ReplyBusy };
    static unsigned lost;
    for (auto outcome : {Accepted, Rejected, NoCompletion, ReplyBusy}) {
        gWifi = saved;
        gWifi.staState = OPD_STA_UP;
        gWifi.queuedConnGen = gWifi.activeConnGen = 1;
        gWifi.cb.onLinkLost = [](int reason) { assert(reason == 4); ++lost; };
        auto &s = gWifi.wpa2;
        s.gtkLen = 16;
        s.gtkKeyIdx = 2;
        s.igtkKeyIdx = 4;
        EapolAction act{};
        act.sendReply = act.replyLast = act.installGtk = act.installIgtk = true;
        act.replyLen = 113;
        auto &job = gWifi.eapol;
        nowMs = outcome == ReplyBusy ? 1 : 10;
        lost = groupReplies = keyPosts = 0;
        job.start(act, 1, gWifi.connBssid, nowMs);
        wifiStepEapol();
        assert(!groupReplies && keyPosts == 1 && !s.gtkInLen && !s.igtkInIdx);
        job.posted(2, kWmiKeyGroup, nowMs);
        job.got = true;
        wifiStepEapol();
        assert(!groupReplies && keyPosts == 2 && s.gtkInLen == 16 && s.gtkInIdx == 2 && !s.igtkInIdx);
        job.posted(4, kWmiKeyGroup, nowMs);
        job.got = outcome != NoCompletion;
        job.status = outcome == Rejected ? 1u : 0u;
        wifiStepEapol();
        if (job.phase != EapolWork::Idle) wifiStepEapol();
        if (outcome == NoCompletion || outcome == ReplyBusy) {
            assert(job.phase == (outcome == ReplyBusy ? EapolWork::Reply : EapolWork::Await));
            nowMs = job.deadline;
            wifiStepEapol();
        }
        assert(job.phase == EapolWork::Idle && keyPosts == 2);
        assert(gWifi.pendDisconnect == (outcome == NoCompletion));
        assert(lost == (outcome == NoCompletion ? 1u : 0u));
        assert(groupReplies == (outcome == Accepted ? 1u : 0u));
        assert(s.igtkInIdx == (outcome == Accepted || outcome == ReplyBusy ? 4 : 0));
    }
    gWifi = saved;
    gWifi.staState = OPD_STA_UP;
    gWifi.queuedConnGen = gWifi.activeConnGen = 1;
    EapolAction pair{};
    pair.sendReply = pair.installPtk = pair.completed = true;
    pair.replyLen = 113;
    auto &job = gWifi.eapol;
    m4At = keyPosts = 0;
    job.start(pair, 1, gWifi.connBssid, nowMs);
    wifiStepEapol();
    assert(m4At && !keyPosts && !gWifi.wpa2.ptkIn);
    gWifi.m4Slot = kDpTxCount;
    wifiStepEapol();
    assert(keyPosts == 1 && !gWifi.wpa2.ptkIn);
    job.posted(0, kWmiKeyPairwise, nowMs);
    job.got = true;
    wifiStepEapol();
    assert(job.phase == EapolWork::Idle && gWifi.wpa2.ptkIn);
    gWifi = saved;
    groupReplies = keyPosts = m4At = nowMs = 0;
}

static void testEapolTimeout() {
    const auto saved = gWifi;
    static unsigned failed, lost;
    static int lossReason;
    for (auto state : {OPD_STA_KEYS, OPD_STA_UP}) {
        for (auto phase : {EapolWork::Reply, EapolWork::M4, EapolWork::Await}) {
            failed = lost = keyPosts = 0;
            lastError = nullptr;
            gWifi.cb.onConnectDone = [](int result) { assert(result == OPD_WIFI_RES_FAIL); ++failed; };
            gWifi.cb.onLinkLost = [](int reason) { lossReason = reason; ++lost; };
            gWifi.staState = state;
            gWifi.queuedConnGen = gWifi.activeConnGen = 1;
            gWifi.eapolRxCount = 0x103;
            gWifi.eapolTxCount = phase == EapolWork::Reply ? 1 : 2;
            EapolAction action{};
            action.sendReply = action.installPtk = true;
            action.replyLen = 113;
            gWifi.eapol.start(action, 1, gWifi.connBssid, 0);
            gWifi.m4Slot = kDpTxCount;
            if (phase == EapolWork::Await) gWifi.eapol.posted(0, 0, 0);
            if (phase == EapolWork::M4) {
                gWifi.eapol.sentM4(0);
                gWifi.m4Slot = 7;
            }
            nowMs = 500;
            wifiStepEapol();
            const bool reply = phase != EapolWork::Await;
            assert(lastError && std::strstr(lastError, reply ? "EAPOL" : "INSTALL_KEY"));
            assert(!keyPosts && gWifi.eapol.phase == EapolWork::Idle && gWifi.m4Slot == kDpTxCount);
            assert(gWifi.pendDisconnect && !gWifi.mutex);
            if (state == OPD_STA_KEYS) {
                assert(failed == 1 && !lost && gWifi.staState == OPD_STA_IDLE && gWifi.connDoneSeq == 1);
                const auto &entry = gWifi.diagRing.entries[0];
                assert(gWifi.diagRing.nextSeq == 1 && entry.stage == (reply ? OPD_JSTG_EAPOL_TO : OPD_JSTG_KEY_INSTALL));
                assert(entry.status == (reply ? (phase == EapolWork::Reply ? 0x301 : 0x302) : 0xfe));
            } else {
                assert(!failed && lost == 1 && gWifi.staState == OPD_STA_UP);
                assert(lossReason == (reply ? 1 : 4));
                assert(gWifi.diagRing.nextSeq == 1 && gWifi.diagRing.entries[0].stage ==
                       (reply ? OPD_JSTG_EAPOL_TO : OPD_JSTG_KEY_INSTALL));
            }
            gWifi = saved;
        }
    }
    nowMs = 0;
}

static bool validTicket(uint64_t ticket) {
    if (cancelReo && reoAttempt == cancelReo) gWifi.awdlTarget.request(false);
    return gWifi.awdlTarget.canPost(ticket, nullptr);
}

static void testAwdlJoinWaits() {
    const uint8_t cmd[44] = {2, 1};
    // OFF invalidates a rate reset even after WMI credit has become available.
    auto &link = gWifi.awdlTarget;
    link.request(true);
    const auto run = link.generation;
    link.complete(run, true);
    link.request(false);
    for (auto op : {AwdlOp::PeerDelete, AwdlOp::PeerCreate, AwdlOp::PeerAssoc}) {
        auto id = op == AwdlOp::PeerDelete ? kWmiCmdPeerDelete :
                  op == AwdlOp::PeerCreate ? kWmiCmdPeerCreate : kWmiCmdPeerAssoc;
        assert(!wifiAwdlCommand(op, id, cmd, sizeof(cmd), 200, cmd, nullptr, run));
        assert(!gWifi.awdlReply.busy());
    }
    // Cancel at each REO doorbell after a successful CREATE.
    alignas(64) static uint8_t dma[kAwdlReoPeerStride];
    auto saved = gWifi.hw;
    gWifi.hw.dmaVa = dma;
    for (unsigned step = 1; step <= 4; ++step) {
        link.request(true);
        link.complete(link.generation, true);
        cancelReo = step;
        reoAttempt = 0;
        assert(wifiAwdlSetupPeerReo(0, cmd, link.generation) == (step == 4));
        assert(reoAttempt == (step == 4 ? 3 : step));
    }
    cancelReo = 0;
    gWifi.hw = saved;
    link = {};
    // A peer delete and STOP can both meet their budgets and together
    // outlast a pending station reply. Neither wait may starve the worker.
    for (auto state : {OPD_STA_KEYS, OPD_STA_UP, OPD_STA_ASSOC}) {
        gWifi.staState = state;
        nowMs = pollsDone = advanced = 0;
        awdlAckAt = 140;
        assert(wifiAwdlCommand(AwdlOp::PeerDelete, kWmiCmdPeerDelete, cmd, 20, 150, cmd));
        const unsigned first = advanced;
        awdlAckAt += 380;
        assert(wifiAwdlCommand(AwdlOp::Stop, kWmiCmdVdevStop, cmd, 12, 400));
        assert(nowMs == 520 && !gWifi.awdlReply.busy());
        if (state == OPD_STA_ASSOC) assert(!pollsDone);
        else assert(first && advanced > first);
    }
    awdlAckAt = 0;
    gWifi.staState = OPD_STA_KEYS;
    gWifi.queuedConnGen = gWifi.activeConnGen = 1;
    EapolAction action{};
    action.installPtk = true;
    action.replyLen = 113;
    // Immediate replies bypass both response loops. Each command must
    // still get the next CE slot. Only M4 can use the independent TCL.
    nowMs = pollsDone = advanced = 0;
    ceAt = 180;
    gWifi.eapol.start(action, 1, gWifi.connBssid, 0);
    assert(wifiAwdlCommand(AwdlOp::BssCreate, kWmiCmdPeerCreate, cmd, sizeof(cmd), 400, cmd));
    assert(wifiAwdlCommand(AwdlOp::Start, kWmiCmdVdevStart, cmd, sizeof(cmd), 500));
    assert(wifiWaitWmi(40) && nowMs == 540);
    assert(m4At >= 5 && m4At < 180 && gWifi.m4Slot == 7 && gWifi.eapol.phase == EapolWork::M4);
    assert(!advanced && !pollsDone);
    for (auto phase : {EapolWork::Install, EapolWork::Authorize, EapolWork::Reply}) {
        gWifi.eapol.phase = phase;
        gWifi.eapol.deadline = nowMs + 500;
        gWifi.eapol.action.installPtk = phase != EapolWork::Reply;
        ceAt = nowMs + 10;
        assert(wifiWaitWmi(12) && gWifi.eapol.phase == phase && !pollsDone);
    }
    // During a rekey, retry M4 on TCL while waiting for a WMI credit.
    // Eleven drains two milliseconds apart take us from 470 to 490 ms.
    gWifi.staState = OPD_STA_UP;
    gWifi.eapol.start(action, 1, gWifi.connBssid, 0);
    nowMs = 470;
    m4At = ceAt = drains = 0;
    testingReadiness = true;
    creditAt = 11;
    assert(wifiWaitWmi(40) && nowMs == 490);
    assert(m4At >= 470 && m4At < 490 && gWifi.eapol.phase == EapolWork::M4 && !pollsDone);
    testingReadiness = false;
    creditAt = drains = 0;

    // GTK reply already left on TCL. DELETE completes immediately, but CE
    // takes another 180 ms. Service the key before starting another AWDL wait.
    for (auto mode : {0u, 1u, 2u, 3u}) {
        nowMs = ceAt = 1;
        auto &target = gWifi.awdlTarget;
        target.request(true);
        gWifi.awdlRun = target.generation;
        if (mode == 1) target.request(false);
        gWifi.pendAwdlSleep = mode == 2;
        keyPosts = 0;
        EapolAction group{};
        group.installGtk = true;
        gWifi.eapol.start(group, 1, gWifi.connBssid, nowMs);
        gWifi.eapol.phase = EapolWork::Install;
        if (mode == 3) gWifi.eapol.deadline = nowMs;
        assert(wifiAwdlCommand(AwdlOp::PeerDelete, kWmiCmdPeerDelete, cmd, 20, 150, cmd));
        assert(keyPosts == unsigned(mode == 0) && !pollsDone);
        assert(nowMs == (mode == 0 ? 181u : 1u) && !gWifi.awdlReply.busy());
        gWifi.pendAwdlSleep = false;
        gWifi.awdlRun = 0;
        target = {};
        gWifi.eapol = {};
    }

    // Never revive an expired, superseded or unavailable join.
    gWifi.staState = OPD_STA_KEYS;
    gWifi.eapol.start(action, 1, gWifi.connBssid, nowMs);
    pollFault = true;
    assert(!wifiWaitWmi(12));
    pollFault = false;
    gWifi.dpReady = false;
    ceAt = nowMs + 10;
    assert(wifiWaitWmi(12));
    gWifi.dpReady = true;
    ++gWifi.queuedConnGen;
    ceAt = nowMs + 10;
    assert(wifiWaitWmi(12));
    --gWifi.queuedConnGen;
    gWifi.eapol.deadline = nowMs;
    ceAt = nowMs + 10;
    assert(wifiWaitWmi(12) && gWifi.eapol.phase == EapolWork::Reply);
    gWifi.eapol = {};
    gWifi.queuedConnGen = gWifi.activeConnGen = 0;
    gWifi.staState = OPD_STA_IDLE;
    ceAt = nowMs = m4At = 0;
}

static bool wifiAwdlDeletePeer(unsigned, unsigned) {
    if (!deletes++) { // A group rekey arrived while waiting for the first DEL.
        gWifi.eapol.start({}, 1, gWifi.connBssid, nowMs);
        gWifi.eapol.phase = EapolWork::Install;
    }
    return true;
}

static void testAwdlStopDuringRekey() {
    const auto saved = gWifi;
    for (unsigned mode = 0; mode < 5; ++mode) {
        gWifi = {};
        gWifi.staState = OPD_STA_UP;
        gWifi.queuedConnGen = gWifi.activeConnGen = mode == 4 ? 2 : 1;
        gWifi.pendAwdlSleep = mode == 2;
        if (mode == 3) gWifi.awdlReply.deferStop(0);
        deletes = 0;
        const bool finished = wifiDeleteAllAwdlHwPeers(mode != 1);
        assert(finished == (mode != 0));
        assert(deletes == (finished ? kAwdlHwMaxPeers : 1u));
    }
    gWifi = saved;
}

static void testDeferredRadioDown() {
    const auto saved = gWifi;
    const auto count = stops;
    auto &t = gWifi.awdlTarget;
    t = {};
    t.seed(gWifi.awdlMac);
    t.request(true);
    const auto id = gWifi.awdlRun = t.generation;
    t.pending = false;
    gWifi.awdlVdevUp = gWifi.awdlVdevStarted = gWifi.awdlEnabled = false;
    gWifi.awdlDownOwed = true; // STOP confirmed, DOWN could not be posted.
    gWifi.awdlReply.deferStop(10);
    wifiFinishAwdlRadio(id, false);
    assert(t.pending && !t.wantsStart() && !t.ticket());
    const auto attempts = starts;
    wifiAwdlApplyTarget();
    assert(stops == count + 1 && starts == attempts && !t.pending);
    t.request(true);
    const auto next = t.generation;
    t.pending = false;
    t.complete(next, true);
    wifiFinishAwdlRadio(id, false);
    assert(!t.pending && t.accepts(next));
    stops = count;
    gWifi = saved;
}

static void testHotspotHandoff() {
    const auto saved = gWifi;
    const auto oldStops = stops;
    auto &pause = opd_awdl_watch::receipt;
    for (bool parked : {false, true}) for (bool off : {false, true}) for (bool late : {false, true}) {
        gWifi = saved;
        auto &t = gWifi.awdlTarget;
        t.seed(gWifi.awdlMac);
        t.request(true);
        const auto id = gWifi.awdlRun = t.generation;
        t.pending = false;
        t.complete(id, true);
        gWifi.awdlEnabled = !parked;
        gWifi.awdlFreqMhz = 5745;
        pause = {};
        if (parked) {
            assert(pause.pause(1, id, 5180) && pause.beginStop(2, true));
            pause.stopped(true, 3);
            t.ready = 0;
        }
        opd2515_ap::AwdlDebt debt{};
        const auto before = stops;
        assert(wifiAwdlYieldToAp(debt, 5745) && !debt.owed && stops == before);
        assert(pause.live() == parked && t.ticket() == (parked ? 0 : id));
        stopDeferred = late;
        assert(wifiAwdlYieldToAp(debt, 5180) == !late);
        assert(debt.owed && !pause.live() && !t.ticket() && t.want && t.pending == late);
        assert(stops == before + 1);
        if (off) t.request(false);
        if (late) {
            assert(!debt.back(false, true) && debt.owed);
            stopDeferred = false;
            wifiAwdlApplyTarget();
        }
        assert(debt.back(false, false));
        wifiAwdlResume();
        assert(t.want == !off && !t.ticket());
        if (!off) assert(t.pending && t.generation != id && t.wantsStart());
        else assert(!t.wantsStart());
    }
    pause = {};
    gWifi = saved;
    stops = oldStops;
}

static void testAwdlTargetDuringJoin() {
    auto &target = gWifi.awdlTarget;
    // Only a required START step can be postponed by a MAC change.
    // Read-only probes (peer restore, rekey, narrow fallback) must not retry.
    const uint8_t next[6] = {6,3};
    for (bool required : {false, true}) {
        target.seed(gWifi.awdlMac);
        target.request(true);
        target.pending = false;
        gWifi.awdlRun = target.generation;
        assert(target.beginMac(next) == opd2515_awdl::MacChange::Apply);
        assert(!wifiAwdlStarting(required));
        target.endMac(nullptr);
        target.complete(gWifi.awdlRun, false);
        assert(target.pending == required && target.failed != required);
        target = {};
        gWifi.awdlRun = 0;
    }
    auto &job = gWifi.eapol;
    gWifi.queuedConnGen = gWifi.activeConnGen = 1;
    job.start({}, 1, gWifi.connBssid, 0);
    gWifi.awdlVdevUp = false;
    target.seed(gWifi.awdlMac);
    target.request(true);
    job.phase = EapolWork::Install;
    for (auto state : {OPD_STA_UP, OPD_STA_KEYS}) {
        gWifi.staState = state;
        wifiAwdlApplyTarget();
        assert(target.pending && !target.ticket() && !starts);
    }
    nowMs = 2000;
    job.phase = EapolWork::Idle; // Waiting for enterprise EAP alone is no reason to defer.
    wifiAwdlApplyTarget();
    const auto id = target.ticket();
    assert(id && !target.pending && starts == 1);
    assert(gWifi.awdlLastPsfTxMs == nowMs);
    nowMs = 0;

    gWifi.awdlVdevStarted = gWifi.awdlVdevUp = true;
    target.request(false);
    for (auto state : {OPD_STA_KEYS, OPD_STA_UP}) {
        gWifi.staState = state;
        for (auto phase : {EapolWork::Reply, EapolWork::M4, EapolWork::Await,
                           EapolWork::Install, EapolWork::Authorize}) {
            if (state == OPD_STA_UP && phase == EapolWork::Authorize) continue;
            job.phase = phase;
            wifiAwdlApplyTarget();
            assert(!target.canPost(id, nullptr) && target.stopping() && !stops);
        }
    }
    job = {}; // A completed join clears its work before reporting UP.
    wifiAwdlApplyTarget();
    assert(!target.pending && stops == 1);

    // Forced and unfinished closes take priority over joins and rekeys.
    job.start({}, 1, gWifi.connBssid, 0);
    job.phase = EapolWork::Install;
    const auto close = [&] {
        for (auto state : {OPD_STA_KEYS, OPD_STA_UP}) {
            gWifi.staState = state;
            target.request(true);
            target.request(false);
            const auto before = stops;
            wifiAwdlApplyTarget();
            assert(stops == before + 1); // Entry into cleanup, not a firmware acknowledgement.
        }
    };
    for (auto forced : {&gWifi.pendAwdlSleep, &gWifi.pendDisconnect}) {
        *forced = true;
        close();
        *forced = false;
    }
    gWifi.awdlReply.stopDeadline = 600;
    close();
    gWifi.awdlReply.stopped();
    assert(gWifi.awdlReply.begin(AwdlOp::Stop));
    close();
    gWifi.awdlReply.clear();
    gWifi.awdlVdevUp = false;
    close(); // Late START, no UP.
    gWifi.awdlVdevStarted = false;
    gWifi.awdlDownOwed = true;
    close();
    gWifi.awdlDownOwed = false;

    // A deferred in-place STOP must restore the same peer without
    // depending on a new announcement. A new ON starts with no peers.
    job = {};
    gWifi.awdlFreqMhz = 5220;
    auto &peer = gWifi.awdl.peers[2];
    peer.inUse = true;
    peer.mac[5] = 9;
    target = {};
    target.seed(gWifi.awdlMac);
    target.request(true);
    target.pending = false;
    target.complete(target.generation, true);
    const auto fresh = starts;
    target.invalidate(true);
    target.pending = false;
    target.defer(target.generation);
    wifiAwdlApplyTarget();
    assert(target.ticket() && restored == 1 && starts == fresh && gWifi.awdlRecoverCount == 1);
    target.invalidate(true);
    target.request(false);
    target.request(true);
    wifiAwdlApplyTarget();
    assert(target.ticket() && restored == 1 && starts == fresh + 1);
    peer = {};
    gWifi.awdlEnabled = false;
    target = {};
    job = {};
    gWifi.awdlVdevUp = true;
    gWifi.queuedConnGen = gWifi.activeConnGen = 0;
    gWifi.staState = OPD_STA_IDLE;
}

// A successful restart returns the firmware to an empty resource table.
// Merely reconfiguring the same endpoint does not release DMA ownership.
static void testColdProbe() {
    using Slot = OpdWifiDebugSlot;
    auto &slot = gWifi.pendDebug;
    // A Stage6 timeout can only retract an unstarted handoff.
    slot.publish(Slot::Pending);
    assert(slot.takePending(Slot::Executing));
    assert(!slot.takePending(Slot::Worker) && opd2515_wifi_debug_executing());
    slot.publish(Slot::Worker);
    assert(!opd2515_wifi_debug_executing());
    slot.publish(Slot::Pending);
    assert(slot.takePending(Slot::Worker) && !opd2515_wifi_debug_executing());

    const bool wasUp = gWifi.awdlVdevUp, wasStarted = gWifi.awdlVdevStarted;
    for (auto owner : {Slot::Worker, Slot::Pending, Slot::Executing, Slot::Serial}) {
        slot.publish(owner);
        assert(!opd2515_wifi_begin_probe() && slot.owner == owner);
    }
    slot.publish(Slot::Cold);
    assert(!opd2515_wifi_debug_executing());
    assert(opd2515_wifi_begin_probe() && !slot.takeCold(Slot::Worker));
    gWifi.vdevCreated = false; // Software state is down, CREATE was already posted.
    gWifi.awdlVdevCreated = gWifi.awdlBssPeerCreated = gWifi.awdlDownOwed = true;
    gWifi.awdlHwPeers[0].held = 1;
    uint32_t next = 0, desc;
    assert(gWifi.mgmtSlots.reserve(WmiFrameSlots::Sta, next, desc));
    assert(gWifi.offchanSlots.reserve(WmiFrameSlots::Offchan, next, desc));
    assert(gWifi.awdlReply.begin(AwdlWmiWait::Op::Stop));
    opd2515_wifi_end_probe(false);
    assert(slot.owner == Slot::Cold && gWifi.awdlReply.busy() && gWifi.awdlDownOwed);
    assert(gWifi.mgmtSlots.used && gWifi.offchanSlots.used && gWifi.awdlHwPeers[0].held);
    assert(gWifi.vdevCreatePosted && wifiInitStaVdev() && created == 1);

    bool publish = false;
    auto *saved = gTxPublishLock;
    gTxPublishLock = &publish;
    assert(opd2515_wifi_begin_probe());
    gWifi.vdevCreated = false;
    opd2515_wifi_end_probe(true);
    gTxPublishLock = saved;
    assert(!publish && !gWifi.mutex && slot.owner == Slot::Cold && !gWifi.vdevCreatePosted);
    assert(!gWifi.awdlReply.busy() && !gWifi.awdlDownOwed && !gWifi.awdlVdevCreated && !gWifi.awdlBssPeerCreated);
    assert(!gWifi.mgmtSlots.used && !gWifi.offchanSlots.used && !gWifi.awdlHwPeers[0].held);
    assert(wifiInitStaVdev() && gWifi.vdevCreated && created == 2);
    assert(!gWifi.awdlVdevStarted && !gWifi.awdlVdevUp);
    gWifi.awdlVdevStarted = wasStarted;
    gWifi.awdlVdevUp = wasUp;
}

static void testDebugReadiness() {
    testingReadiness = true;
    wifiDebugPump(false, false);
    wifiDebugPump(false, true);
    assert(!drains && !debugReo); // the serial waiter cannot race the worker
    pollFault = true;
    wifiDebugPump(true, false);
    pollFault = false;
    assert(!drains);
    wifiDebugPump(true, true);
    assert(!drains && debugReo == 1);
    wifiDebugPump(true, false);
    assert(drains == 1 && debugReo == 1);
    drains = 0;
    gWifi.debugSending = true;
    creditAt = 1;
    assert(wifiWaitWmi(24) && drains == 1 && !nowMs);
    creditAt = 3;
    assert(!wifiWaitWmi(24) && drains == 1 && !nowMs); // Another send in the same command.
    gWifi.debugSending = false;
    assert(wifiWaitWmi(24) && drains == 3 && nowMs == 2);

    // Same negotiated budget as the HTC startup vector. Both 80-byte
    // DBGLOG_CFG messages cost one credit. Only the first drain is allowed.
    gWifi.debugSending = true;
    for (unsigned returned : {0u, 1u}) {
        drains = dbgPosts = 0;
        gWifi.debugDrained = false;
        gWifi.wmiTxCredits = 1;
        creditReturn = returned;
        creditAt = 0;
        assert(wifiSetDbglogEnable(true) == (returned != 0));
        assert(drains == 1 && dbgPosts == 2 * returned && gWifi.dbglogEnabled == (returned != 0));
    }
    drains = creditReturn = 0;
    gWifi.debugDrained = false;
    creditAt = 1;
    assert(wifiSetStaKeepalive(30) && drains == 1 && nowMs == 2);
    // A successful manual interval must outlive this join's pending
    // 30 s default, without suppressing WMM or the PS tail (stock seq 971, 1429).
    gWifi.activeConnGen = 7;
    auto &params = gWifi.staParams;
    for (auto step : {StaParamWork::Wmm, StaParamWork::Keepalive}) {
        for (unsigned interval : {0u, 45u}) for (bool sent : {true, false}) {
            params = {7, step};
            creditAt = drains + !sent; // The single debug drain was used above.
            assert(wifiSetStaKeepalive(interval) == sent);
            if (step == StaParamWork::Wmm) {
                assert(params.next(7, true, 0) == 124);
                params.posted();
            }
            if (!sent) {
                assert(params.next(7, true, 0) == 40);
                params.posted();
            }
            assert(params.next(7, true, 0) == 16 && params.step == StaParamWork::FirstPs);
            params = {8, StaParamWork::Wmm};
            params.posted();
            assert(params.next(8, false, 0) == 40);
        }
    }
    params = {};
    gWifi.activeConnGen = 0;
    gWifi.debugSending = false;
    creditAt = 0;

    gWifi.vdevCreated = false;
    gWifi.pendStaPsOp = 1;
    wifiStepStaParams();
    assert(!psOff && gWifi.pendStaPsOp == 1);
    assert(!wifiInitStaVdev() && !gWifi.vdevCreatePosted && !created);
    allowCreate = true;
    assert(!wifiInitStaVdev() && !gWifi.vdevCreated && gWifi.vdevCreatePosted && created == 1);
    wifiStepStaParams();
    assert(!psOff && gWifi.pendStaPsOp == 1);
    allowRx = true;
    assert(wifiInitStaVdev() && gWifi.vdevCreated && created == 1);
    wifiStepStaParams();
    assert(psOff == 1 && !gWifi.pendStaPsOp);
    // The ordered worker path must also restore the listen interval after PS mode.
    const auto beforePs = gWifi;
    gWifi.staState = OPD_STA_UP;
    gWifi.queuedConnGen = gWifi.activeConnGen = 7;
    gWifi.staPsAutoEnable = true;
    for (auto interval : {1u, 3u, 10u}) {
        gWifi.staPsListen = interval;
        gWifi.staParams = {7u, StaParamWork::Enable};
        listenSent = 0;
        creditAt = drains + 1;
        wifiStepStaParams();
        assert(!listenSent && gWifi.staParams.step == StaParamWork::Enable);
        creditAt = 0;
        wifiStepStaParams();
        assert(listenSent == interval && gWifi.staPsEnabled);
    }
    gWifi = beforePs;
    testColdProbe();
    testingReadiness = false;

    uint32_t mhz = 5180;
    assert(parseAwdlMhz("", true, mhz) && mhz == 0);
    assert(!parseAwdlMhz("", false, mhz));
    for (const char *s : {"0", "0x", "x", "149", "5181", "5180junk", "5180 2", "4294972476", "0x10000143c"})
        for (bool optional : {false, true}) assert(!parseAwdlMhz(s, optional, mhz));
    assert(parseAwdlMhz(" 2412 ", true, mhz) && mhz == 2412);
    assert(parseAwdlMhz("0X1671", false, mhz) && mhz == 5745);
    assert(parseAwdlMhz("5885", false, mhz) && mhz == 5885);
    const char *multi = "5180 250";
    assert(parseHexOrDecU32(&multi, &mhz) && mhz == 5180);
    assert(parseHexOrDecU32(&multi, &mhz) && mhz == 250);
}

// Inject only the results of already processed RX events. No radio or wall clock.
enum class PeerAt {
    Poll, Wait, Batch, CommitRetry, ConfirmRetry, Cancel, Replace, Stalled, Refused,
    ReplaceOnPoll, NewCommit, Failed
};
static PeerAt peerAt;
static unsigned commits, confirmCalls, confirms;

static void wmiDrainEvents(unsigned burst, bool) {
    if (testingAp) return drainAp();
    if (testingSleep) {
        ++drains;
        if (suspendPosts && suspendAnswer) {
            gHtcEp0Last = suspendAnswer;
            ++gHtcEp0Seq;
            suspendAnswer = 0;
        }
        if (resumePosts && answerResume) { ++gFwResumeSeq; answerResume = false; }
        return;
    }
    if (awdlAckAt || ceAt) {
        assert(!gWifi.mutex);
        if (gWifi.awdlReply.busy() && nowMs >= awdlAckAt) gWifi.awdlReply.done = true;
        return;
    }
    if (testingReadiness) {
        wifiReapMgmtRxSrng();
        if (frameCompletion && burst == gWifi.ce2.status.nent) frameCompletion();
        if (burst == 8) ++drains;
        if (creditReturn) assert(gWifi.wmiLimits.giveBack(gWifi.wmiTxCredits, creditReturn));
        return;
    }
    if (!gWifi.saeConfirmTxLen) {
        if (peerAt == PeerAt::CommitRetry) return; // Both events arrive during the next wait.
        gWifi.saeConfirmTxLen = sizeof(gWifi.saeConfirmTxBuf);
        gWifi.saeRxState = 2u;
        if (peerAt == PeerAt::Batch || peerAt == PeerAt::NewCommit || peerAt == PeerAt::Failed)
            gWifi.saeRxState = 3u;
    } else if (confirms && (peerAt == PeerAt::Poll || peerAt == PeerAt::ReplaceOnPoll)) {
        gWifi.saeRxState = 3u;
        if (peerAt == PeerAt::ReplaceOnPoll) queueJoin('B');
    }
}

static bool wifiWaitMgmt(uint32_t len, uint32_t gen) {
    assert(len == 64 && !gWifi.mutex);
    if (!commits) {
        assert(!gWifi.saeConfirmTxLen && !gWifi.saeRxState);
        return true;
    }
    // The last drain while waiting for a credit may also deliver a peer result.
    assert(wmiWaitStep(staRequestCurrent(gen), 49, 50, [] { return false; }) == HtcTxResult::Blocked);
    switch (peerAt) {
        case PeerAt::Poll: case PeerAt::ReplaceOnPoll: case PeerAt::Batch: break;
        case PeerAt::NewCommit: gWifi.saeRxState = 2u; break;
        case PeerAt::Failed: gWifi.saeRxState = 4u; break;
        case PeerAt::CommitRetry:
            if (gWifi.saeConfirmTxLen) break;
            gWifi.saeConfirmTxLen = sizeof(gWifi.saeConfirmTxBuf);
            gWifi.saeRxState = 3u;
            break;
        case PeerAt::ConfirmRetry: if (confirms) gWifi.saeRxState = 3u; break;
        default: gWifi.saeRxState = 3u; break;
    }
    if (peerAt == PeerAt::Cancel) opd2515_wifi_req_disconnect();
    const auto step = wmiWaitStep(staRequestCurrent(gen), 50, 50, [] { return peerAt != PeerAt::Stalled; });
    if (peerAt == PeerAt::Replace) queueJoin('B'); // After the transport found room.
    return step == HtcTxResult::Ready;
}

static bool wifiSendMgmtFrame(const uint8_t *buf, uint32_t len, uint32_t) {
    if (buf == gWifi.mgmtFrameBuf) { ++commits; return true; }
    assert(buf == gWifi.saeConfirmTxBuf && len == 64);
    ++confirmCalls;
    if (peerAt == PeerAt::Refused) return false;
    ++confirms;
    return true;
}

static void testSaeConfirmOrdering() {
    using At = PeerAt;
    using R = SaeResult;
    const struct { At at; R result; unsigned calls, sent; } cases[] = {
        {At::CommitRetry, R::Accepted, 1, 1}, {At::ConfirmRetry, R::Accepted, 1, 1},
        {At::Poll, R::Accepted, 1, 1}, {At::Wait, R::Accepted, 1, 1},
        {At::Batch, R::Accepted, 1, 1}, {At::NewCommit, R::Failed, 3, 3},
        {At::Cancel, R::NotSent, 0, 0}, {At::Replace, R::NotSent, 0, 0},
        {At::Stalled, R::NotSent, 0, 0}, {At::Refused, R::NotSent, 1, 0},
        {At::ReplaceOnPoll, R::NotSent, 1, 1}, {At::Failed, R::Failed, 0, 0},
    };
    for (auto c : cases) {
        queueJoin('A');
        runQueueStep();
        gWifi.activeConnGen = gWifi.activeConnReq.gen;
        gWifi.sae.committed = true;
        gWifi.saeConfirmTxLen = 64; // Left over from a previous exchange.
        commits = confirmCalls = confirms = 0;
        peerAt = c.at;
        assert(wifiExchangeSae(gWifi.activeConnReq) == c.result);
        assert(commits == 1 && confirmCalls == c.calls && confirms == c.sent);
        if (c.at == At::Replace || c.at == At::ReplaceOnPoll) {
            assert(opd2515_wifi_has_pending_connect());
            runQueueStep();
            assert(gWifi.activeConnReq.ssid[0] == 'B');
        }
        opd2515_wifi_req_disconnect();
        runQueueStep();
    }
}

// Compile the bridge callbacks with the same queue and observed event sinks.
static struct Bridge {
    IOLock *ioctlLock = &ioctlMutex;
    OpdWifiRecovery recovery;
    bool power = true, linkSuppressed = false, linkDownPosted = false, joinPending = false, enterpriseAssocAccepted = false;
    uint32_t expectedJoinGen = 0, manualJoinGen = 0;
    AssocDelivery assocDelivery;
    AssocEvent27 assocEvTmp = {};
    DriverAvailableEvent availEvTmp = {};
    bool attached = true;
    uint8_t event[548] = {};
    size_t eventLen = 0;
    int assocResult = kAssocPending;
    unsigned down = 0, assoc = 0, linkUp = 0, linkOff = 0;
    bool announceDriver = false;
    unsigned available = 0, unavailable = 0, powerEvents = 0;
    uint32_t scanning = 0;
    uint64_t scanStartMs = 0;
    bool keyed = false;
    uint32_t connectionId = 0u;
} gNet;
static void ensureLocks() {}
static void opd_wifi_fault_note(OpdFaultEvent, int) {}
static void opd2515_wifi_forget_scan_coverage() {}
static void postLinkDown(bool involuntary, int) {
    assert(ioctlMutex && !gWifi.mutex);
    if (!involuntary) assert(!opd2515_wifi_get_queued_join_gen() && opd2515_wifi_teardown_pending());
    ++gNet.down;
}

static void sm8845_usbcon_printf(const char *fmt, ...) {
    if (std::strstr(fmt, "ERROR:")) lastError = fmt;
}
static void opd_wifi_fault_note(OpdFaultEvent, uint32_t, int) {}
static void opd2515_ethernet_wifi_speed(uint64_t) {}
static void opd2515_wifi_awdl_radio_power(int) {}
static void postEvent(uint32_t code, const void *payload, size_t len) {
    assert(ioctlMutex);
    if (code == 55) {
        assert(payload && len == 248);
        if (static_cast<const DriverAvailableEvent *>(payload)->available) ++gNet.available;
        else ++gNet.unavailable;
    }
    if (code == kEvPowerChanged) ++gNet.powerEvents;
    if (code != 9) return; // KEV_IEEE80211 association result
    assert((!payload && !len) || (payload && len == sizeof(gNet.event)));
    ++gNet.assoc;
    gNet.eventLen = len;
    if (len) memcpy(gNet.event, payload, len);
}
static void postLink(bool up) { assert(ioctlMutex); if (up) ++gNet.linkUp; else ++gNet.linkOff; }

#include "../board/opd2515/package/Opd2515WifiNet.cpp"
#undef OPD2515_WIFI_QUEUE_HOST_TEST

static unsigned attachCalls;
extern "C" void opd2515_wifi_net_attach() {
    assert(!ioctlMutex && !recovering() && gWifi.autoInitDone && !gNet.attached);
    ++attachCalls;
    gNet.attached = true;
}

// OPPO ffca9066 WMI_MGMT_TX and OFFCHAN completion ownership, see
// testWmiFrameSlots. Hold the completion while leaving HTC/CE available.
static void testWmiFrameRecovery() {
    using S = WmiFrameSlots;
    const auto saved = gWifi;
    const auto net = gNet;
    bool publish = false;
    auto *const lock = gTxPublishLock;
    gTxPublishLock = &publish;
    testingReadiness = true;
    for (auto kind : {S::Sta, S::Awdl, S::Offchan}) {
        gWifi = saved;
        gNet = {};
        gWifi.staState = OPD_STA_IDLE;
        gWifi.awdlVdevUp = true;
        auto &pool = kind == S::Offchan ? gWifi.offchanSlots : gWifi.mgmtSlots;
        uint32_t next = 0, id = 0;
        for (unsigned i = 0; i < (kind == S::Offchan ? 32u : 31u); ++i)
            assert(pool.reserve(kind == S::Offchan ? S::Offchan : S::Awdl, next, id));
        nowMs = creditAt = drains = 0;
        if (kind == S::Sta) {
            gWifi.activeConnGen = gWifi.queuedConnGen = 1;
            gWifi.staState = OPD_STA_AUTH;
            assert(wifiWaitWmi(wmiFrameLen(30, false), 1, 0, WmiWait::Management));
            assert(pool.reserve(kind, next, id) && pool.full());
            assert(!pool.reserve(S::Sta, next, id) && pool.blocked == S::Free); // A nonblocking reply.
            // Neither cancellation nor an exhausted transport proves a slot stall.
            assert(!wifiWaitWmi(wmiFrameLen(30, false), 2, 0, WmiWait::Management) && !nowMs);
            assert(pool.blocked == S::Free);
            creditAt = UINT32_MAX;
            assert(!wifiWaitWmi(wmiFrameLen(30, false), 1, 0, WmiWait::Management) && nowMs == 50);
            assert(pool.blocked == S::Free);
            nowMs = drains = creditAt = 0;
            gWifi.staState = OPD_STA_ASSOC;
            assert(!wifiWaitWmi(wmiFrameLen(64, false), 1, 0, WmiWait::Management));
            assert(nowMs == 200 && drains == 100 && !wifiFrameRecoveryNeeded());
            uint32_t ignored;
            assert(!pool.reserve(S::Awdl, next, ignored)); // Do not hide an ordered stall.
            gWifi.staState = OPD_STA_IDLE;
            assert(!wifiFrameRecoveryNeeded()); // Keep a working direct link.
            pool.retireAwdl();
            gWifi.awdlVdevUp = false;
            // A same-channel hotspot can outlive a failed station join.
            ApRuntime ap{};
            testingAp = &ap;
            ap.up = true;
            assert(!wifiFrameRecoveryNeeded());
            ap.up = false;
            assert(wifiFrameRecoveryNeeded());
            testingAp = nullptr;
        } else {
            gNet.power = false;
            gWifi.awdlVdevUp = false;
            assert(!wifiFrameRecoveryNeeded()); // Occupancy alone is not a failure.
            gNet.power = true;
            gWifi.awdlVdevUp = true;
            assert(!pool.reserve(kind, next, id));
            assert(!wifiFrameRecoveryNeeded()); // No bounce during AWDL.
            pool.retireAwdl();
            gWifi.awdlVdevUp = false;
            assert(!wifiFrameRecoveryNeeded()); // An in-place STOP isn't radio-off.
            for (auto sleep : {OpdWifiRecovery::Sleeping, OpdWifiRecovery::Waking}) {
                gNet.recovery.sleep = sleep;
                assert(opd2515_wifi_net_radio_off(true) && !wifiFrameRecoveryNeeded());
            }
            gNet.recovery.sleep = OpdWifiRecovery::Awake;
            gNet.power = false;
        }
        for (auto state : {OPD_STA_UP, OPD_STA_KEYS, OPD_STA_AUTH, OPD_STA_ASSOC}) {
            gWifi.staState = state;
            assert(!wifiFrameRecoveryNeeded());
        }
        gWifi.staState = OPD_STA_IDLE;
        for (auto *busy : {&gWifi.scanActive, &gWifi.pendDisconnect, &gWifi.pendScan.pending,
                           &gWifi.pendConn.pending, &gWifi.vdevStarted, &gWifi.peerCreated, &gWifi.vdevUp,
                           &gWifi.awdlEnabled, &gWifi.awdlVdevStarted, &gWifi.awdlDownOwed,
                           &gWifi.awdlTarget.pending, &gWifi.awdlTarget.changing, &gSocAsleep}) {
            *busy = true;
            assert(!wifiFrameRecoveryNeeded());
            *busy = false;
        }
        assert(gWifi.awdlReply.begin(AwdlOp::Stop));
        assert(!wifiFrameRecoveryNeeded());
        gWifi.awdlReply.clear();
        gWifi.awdlReply.deferStop(nowMs);
        assert(!wifiFrameRecoveryNeeded());
        gWifi.awdlReply.stopped();
        gSocWantAsleep = 1;
        assert(!wifiFrameRecoveryNeeded());
        gSocWantAsleep = 0;
        assert(pool.release(id ^ 0x10000u).kind == S::Free);
        assert(wifiFrameRecoveryNeeded() && !pool.canReserve(kind)); // No early DMA release.
        if (kind == S::Sta) {
            frameCompletion = [] { assert(gWifi.mgmtSlots.release(31).kind == S::Sta); };
            assert(!wifiFrameRecoveryNeeded()); // A report queued on CE2 wins.
            frameCompletion = nullptr;
        } else {
            assert(pool.release(id).kind == S::Retired);
        }
        assert(pool.canReserve(kind) && !wifiFrameRecoveryNeeded());
        assert(pool.reserve(kind, next, id) && !wifiFrameRecoveryNeeded());
    }
    gTxPublishLock = lock;
    testingReadiness = false;
    nowMs = drains = 0;
    gWifi = saved;
    gNet = net;
}

// The worker owns the radio after the first boot attempt, even without en0.
// Only an explicit retry can revive it. Attachment itself announces readiness.
static void testFirstBringupRetry() {
    for (bool ce : {false, true}) {
        gNet = {};
        gNet.attached = false;
        gWifi.ceReady = ce;
        gWifi.autoInitDone = false;
        attachCalls = 0;
        // Direct initialization is valid before the worker's first attempt.
        wifiDebugBringup(true);
        assert(debugInits == 1 && debugDumps == 1);
        debugInits = debugDumps = 0;
        wifiFinishBringup(false);
        assert(gNet.recovery.offline() && !opd2515_wifi_net_retry_pending());
        wifiDebugBringup(true);
        assert(opd2515_wifi_net_retry_pending() && !debugInits && !debugDumps);
        gNet.power = false;
        gNet.recovery.setPower(false);
        assert(gNet.recovery.offline() && !opd2515_wifi_net_retry_pending());
        assert(opd2515_wifi_net_retry_offline() && gNet.power);
        auto epoch = opd2515_wifi_net_begin_recovery();
        wifiFinishBringup(false, &epoch);
        assert(gNet.recovery.offline() && !recovering() && !attachCalls && !gWifi.autoInitDone);
        assert(opd2515_wifi_net_retry_offline());
        epoch = opd2515_wifi_net_begin_recovery();
        gWifi.ceReady = true;
        wifiFinishBringup(true, &epoch);
        assert(gNet.attached && attachCalls == 1 && gNet.recovery.acceptsRequests(gNet.power));
        assert(!gNet.available && !gNet.unavailable && !gNet.powerEvents);
        epoch = opd2515_wifi_net_begin_recovery();
        wifiFinishBringup(true, &epoch);
        assert(attachCalls == 1 && gNet.available == 1 && gNet.powerEvents == 1);
    }
}

// Exercise the actual sleep worker and bridge. HTC 6/7 and WMI IDs use the
// independent Linux ath12k vectors in testWifiSuspendCommands().
static void testSocWake() {
    testingSleep = true;
    gWifi.awdlVdevUp = gWifi.awdlVdevStarted = gWifi.awdlDownOwed = false;
    gWifi.awdlReply = {};
    gWifi.staState = OPD_STA_IDLE;
    gWifi.scanActive = false;
    gWifi.ceReady = gWifi.autoInitDone = true;
    awdlAckAt = ceAt = 0;
    auto start = [](unsigned reply = 6, bool powered = true) {
        gNet = {};
        gNet.power = powered;
        gSocAsleep = pollFault = recoveryActive = rejectResume = failWake = false;
        gSocWantAsleep = 0;
        gSocDone.publish(OpdWifiSoc::Awake);
        answerResume = true;
        suspendAnswer = reply;
        suspendPosts = resumePosts = idleOff = drains = creditAt = 0;
        sleepStep = [] {
            assert(!ioctlMutex);
            if (opd2515_wifi_teardown_pending()) wifiDoDisconnect();
            else wifiSocTick();
        };
    };
    auto open = [] {
        opd2515_wifi_net_on_client_opened();
        IOLockLock(&ioctlMutex);
        announceClientOpen();
        IOLockUnlock(&ioctlMutex);
    };
    auto power = [](bool on) {
        IOLockLock(&ioctlMutex);
        setUserPower(on);
        IOLockUnlock(&ioctlMutex);
    };
    for (unsigned reply : {6u, 7u, 0u}) {
        start(reply);
        gHtcEp0Last = 6; // A previous DONE is not this suspend's reply.
        opd2515_wifi_net_sleep(1);
        assert(socAsleep() && suspendPosts == 1);
        creditAt = UINT32_MAX;
        opd2515_wifi_net_sleep(0);
        assert(!resumePosts && ringFaulted() == (reply == 6));
        assert(idleOff == (reply != 6) && gNet.available == (reply != 6));
    }
    start(0);
    creditAt = UINT32_MAX;
    opd2515_wifi_net_sleep(1);
    opd2515_wifi_net_sleep(0);
    assert(!suspendPosts && !resumePosts && !ringFaulted() && gNet.available == 1);
    start();
    opd2515_wifi_net_sleep(1);
    rejectResume = true;
    opd2515_wifi_net_sleep(0);
    open();
    assert(ringFaulted() && !gNet.available && !idleOff && opd2515_wifi_soc_sleep(0));
    start();
    opd2515_wifi_net_sleep(1);
    answerResume = false;
    opd2515_wifi_net_sleep(0);
    assert(!ringFaulted() && resumePosts == 1 && idleOff == 1 && gNet.available == 1);
    start();
    opd2515_wifi_net_sleep(1);
    failWake = true;
    opd2515_wifi_net_sleep(0);
    assert(ringFaulted() && !resumePosts && !gNet.available);
    start();
    opd2515_wifi_net_on_client_opened();
    opd2515_wifi_net_sleep(1);
    assert(!gNet.announceDriver);
    open();
    assert(!gNet.available);
    opd2515_wifi_net_sleep(0);
    open();
    assert(gNet.available == 2); // one wake, one genuinely new open
    start(6, false);
    opd2515_wifi_net_sleep(1);
    power(true);
    open();
    assert(gNet.power && !gNet.available && !gNet.powerEvents);
    sleepStep = nullptr;
    opd2515_wifi_net_sleep(0); // caller times out, worker completes later
    open();
    assert(!gNet.available && socAsleep());
    assert(!wifiSocTick() && gNet.available == 1 && gNet.powerEvents == 1);
    // A late completion must not open the bridge after another sleep.
    start();
    opd2515_wifi_net_sleep(1);
    const auto pump = sleepStep;
    sleepStep = nullptr;
    opd2515_wifi_net_sleep(0);
    opd2515_wifi_net_sleep(1);
    opd2515_wifi_net_wake_done();
    open();
    assert(!gNet.available && !gNet.recovery.acceptsRequests(true));
    sleepStep = pump;
    opd2515_wifi_net_sleep(0);
    assert(gNet.available == 1 && resumePosts == 1);
    // The next suspend has no reply. The previous DONE cannot force a reset.
    opd2515_wifi_net_sleep(1);
    creditAt = UINT32_MAX;
    opd2515_wifi_net_sleep(0);
    assert(!ringFaulted() && gNet.available == 2 && suspendPosts == 2 && resumePosts == 1);
    // Disassociate after PM returns. Neither a repeated wake nor a late
    // completion (SSR or the original worker) may undo that newer request.
    for (bool recover : {true, false}) {
        start();
        opd2515_wifi_net_sleep(1);
        if (recover) rejectResume = true;
        else sleepStep = nullptr;
        opd2515_wifi_net_sleep(0);
        assert(ringFaulted() == recover && gNet.recovery.sleep == OpdWifiRecovery::Waking);
        const auto epoch = recover ? opd2515_wifi_net_begin_recovery() : 0u;
        IOLockLock(&ioctlMutex);
        disconnectUser();
        IOLockUnlock(&ioctlMutex);
        const auto intent = gNet.recovery.intent;
        opd2515_wifi_net_sleep(0);
        if (recover) {
            pollFault = false;
            gSocDone.publish(OpdWifiSoc::Awake);
            opd2515_wifi_net_end_recovery(epoch, true);
        } else assert(!wifiSocTick());
        open();
        assert(gNet.recovery.sleep == OpdWifiRecovery::Awake && gNet.recovery.intent == intent);
        assert(gNet.recovery.cancelled && gNet.linkSuppressed && !gNet.available && !gNet.powerEvents);
        power(true);
        open();
        assert(!gNet.recovery.cancelled && gNet.available == 1 && gNet.powerEvents == 1);
    }
    for (bool early : {false, true}) for (bool ready : {false, true}) {
        start();
        opd2515_wifi_net_sleep(1);
        power(true);
        const auto epoch = opd2515_wifi_net_begin_recovery();
        gSocAsleep = false;
        gSocDone.publish(OpdWifiSoc::Awake);
        if (early) opd2515_wifi_net_end_recovery(epoch, ready);
        open();
        assert(!gNet.available);
        opd2515_wifi_net_sleep(0);
        opd2515_wifi_net_end_recovery(epoch, ready);
        opd2515_wifi_net_end_recovery(epoch, ready);
        assert(gNet.available == ready && gNet.unavailable == !ready);
        assert(!gNet.recovery.retryPending() && gNet.recovery.offline() == !ready);
        assert(gNet.recovery.sleep == OpdWifiRecovery::Awake);
        if (!ready) {
            power(true);
            assert(gNet.recovery.retryPending());
            const auto retry = opd2515_wifi_net_begin_recovery();
            opd2515_wifi_net_end_recovery(epoch, true);
            assert(!gNet.available && gNet.recovery.current(retry));
            opd2515_wifi_net_end_recovery(retry, true);
            assert(gNet.available == 1 && !gNet.recovery.retryPending());
        }
    }
    // The radio restart straddles a whole sleep/wake cycle. Paying the
    // outstanding "driver gone" notification must also reopen admission.
    for (bool tell : {true, false}) {
        start();
        sleepStep = nullptr;
        gNet.recovery.tell = tell;
        const auto epoch = opd2515_wifi_net_begin_recovery();
        assert(gNet.recovery.gone == tell);
        opd2515_wifi_net_sleep(1);
        opd2515_wifi_net_sleep(0);
        assert(gNet.recovery.sleep == OpdWifiRecovery::Waking);
        opd2515_wifi_net_end_recovery(epoch, true);
        if (opd2515_wifi_teardown_pending()) wifiDoDisconnect();
        assert(!wifiSocTick());
        assert(gNet.unavailable == tell && gNet.available == 1 && gNet.powerEvents == 1);
        assert(!gNet.recovery.gone && !gNet.linkSuppressed && gNet.recovery.acceptsRequests(true));
    }
    testingSleep = false;
    sleepStep = nullptr;
}

static void checkAssocEvent(bool modern, uint32_t result, const uint8_t *bssid);

static void testRetiringLinkLoss() {
    enum Case { Active, Queued, Dequeued, Cancelled, Manual, Recovery };
    for (auto scenario : {Active, Queued, Dequeued, Cancelled, Manual, Recovery}) {
        gNet = {};
        queueJoin('A');
        runQueueStep();
        gWifi.activeConnGen = gWifi.activeConnReq.gen;
        if (scenario != Active) queueJoin('B');
        gNet.expectedJoinGen = opd2515_wifi_get_queued_join_gen();
        gNet.joinPending = scenario != Active && scenario != Manual && scenario != Cancelled;
        if (scenario == Dequeued) runQueueStep();  // B dequeued, draining A
        if (scenario == Manual) gNet.manualJoinGen = gNet.expectedJoinGen;
        const uint32_t epoch = scenario == Recovery ? opd2515_wifi_net_begin_recovery() : 0u;
        if (scenario == Cancelled) opd2515_wifi_req_disconnect();
        onLinkLost(1);
        const bool waiting = scenario == Queued || scenario == Dequeued;
        assert(gNet.joinPending == waiting && gNet.linkSuppressed == !waiting);
        assert(gNet.down == (waiting ? 0u : 1u));
        if (scenario == Recovery) {
            checkAssocEvent(true, kAssocFailed, nullptr);
            assert(gNet.recovery.finish(epoch, true, gNet.power, gNet.linkSuppressed));
            recoveryActive = false;
        } else {
            assert(!gNet.assoc);
        }
        if (scenario == Manual) assert(gNet.manualJoinGen == gNet.expectedJoinGen);
        opd2515_wifi_req_disconnect();
        runQueueStep();
    }

    // Interleaved KICKOUT/ROAM during VDEV_RESTART wait followed by recovery,
    // plus direct recovery on a live link with no prior KICKOUT and no pending join:
    //   mode 0: KICKOUT then recovery (no new join)      -> down == 1 (deduplicated)
    //   mode 1: join B queued before KICKOUT, recovery   -> down == 1 + join B failed
    //   mode 2: KICKOUT then join B queued, recovery     -> down == 2 + join B failed
    //   mode 3: direct recovery on live link (no KICKOUT)-> down == 1 (begin_recovery's linkSuppressed must not suppress!)
    for (int mode : {0, 1, 2, 3}) {
        gNet = {};
        queueJoin('A');
        runQueueStep();
        gWifi.activeConnGen = gWifi.activeConnReq.gen;
        gNet.expectedJoinGen = gWifi.activeConnGen;
        if (mode == 1) {
            queueJoin('B');
            finishJoinAdmission(0, true, false);
        }
        if (mode != 3) {
            onLinkLost(4); // KICKOUT/ROAM arrives while FollowIo::answer() drains WMI events
            assert(gNet.down == (mode == 1 ? 0u : 1u));
        }
        if (mode == 2) {
            queueJoin('B');
            finishJoinAdmission(0, true, false);
        }
        const uint32_t epoch = opd2515_wifi_net_begin_recovery();
        assert(gNet.linkSuppressed);
        onLinkLost(1); // recoverWifi() runs after RESTART timeout / fatal fault
        if (mode == 0 || mode == 3) {
            assert(gNet.down == 1u && !gNet.assoc && gNet.linkSuppressed && gNet.linkDownPosted);
        } else {
            assert(gNet.down == (mode == 1 ? 1u : 2u) && !gNet.joinPending && gNet.linkSuppressed && gNet.linkDownPosted);
            checkAssocEvent(true, kAssocFailed, nullptr);
        }
        assert(gNet.recovery.finish(epoch, true, gNet.power, gNet.linkSuppressed));
        recoveryActive = false;
        opd2515_wifi_req_disconnect();
        runQueueStep();
    }
    // After a prior link-down and reconnect (UI or manual), a subsequent direct recovery must notify link-down again.
    {
        gNet = {};
        queueJoin('A');
        runQueueStep();
        gWifi.activeConnGen = gWifi.activeConnReq.gen;
        gNet.expectedJoinGen = gWifi.activeConnGen;
        onLinkLost(4);
        assert(gNet.down == 1u && gNet.linkDownPosted);
        queueJoin('B');
        finishJoinAdmission(0, true, false);
        assert(!gNet.linkDownPosted);
        runQueueStep();
        gWifi.activeConnGen = gWifi.activeConnReq.gen;
        gWifi.doneConnGen = gWifi.activeConnGen;
        onConnectDone(OPD_WIFI_RES_OK);
        assert(!gNet.joinPending && !gNet.linkDownPosted);
        const uint32_t epoch = opd2515_wifi_net_begin_recovery();
        onLinkLost(1);
        assert(gNet.down == 2u && gNet.linkDownPosted);
        assert(gNet.recovery.finish(epoch, true, gNet.power, gNet.linkSuppressed));
        recoveryActive = false;
        opd2515_wifi_req_disconnect();
        runQueueStep();
    }
}

static opd2515_awdl::AwdlPost rawResult;
static bool rawLocked;
static bool wifiSendMgmtFrameOnVdev(uint32_t id, const uint8_t *frame, uint32_t len, uint32_t freq,
                                   bool awdl, uint16_t *, bool *blocked) {
    assert(id == 1 && awdl && freq == 5220 && len == 40 && frame[0] == 0xd0);
    rawLocked = gWifi.mutex;
    *blocked = rawResult == opd2515_awdl::AwdlPost::Busy;
    return rawResult == opd2515_awdl::AwdlPost::Sent;
}

static void testRawActionSequence() {
    using opd2515_awdl::AwdlPost;
    const uint8_t dst[6] = {2, 4};
    uint8_t body[16] = {};
    body[6] = opd2515_awdl::kAwdlSubtypeMif;
    body[8] = body[12] = 1; // Caller already supplied timestamps.
    gWifi.awdl.tx80211Seq = 4095;
    for (auto result : {AwdlPost::Busy, AwdlPost::Rejected, AwdlPost::Sent}) {
        rawResult = result;
        rawLocked = false;
        bool busy = false;
        const bool sent = wifiAwdlSendRawActionBody(dst, 0, body, sizeof(body), &busy);
        assert(sent == (result == AwdlPost::Sent) && busy == (result == AwdlPost::Busy));
        assert(gWifi.awdl.tx80211Seq == 4095 + sent && gWifi.awdl.txMifTotal == unsigned(sent));
        assert(rawLocked && !gWifi.mutex && opd2515_wmi::rdLe16(gWifi.awdlTxFrameBuf + 22) == 0xfff0);
        assert(!memcmp(gWifi.awdlTxFrameBuf + 24, body, sizeof(body)));
    }
    body[8] = body[12] = 0;
    bool busy = false;
    assert(wifiAwdlSendRawActionBody(dst, 0, body, sizeof(body), &busy));
    assert(!busy && gWifi.awdl.tx80211Seq == 4097 && opd2515_wmi::rdLe16(gWifi.awdlTxFrameBuf + 22) == 0);
    assert(opd2515_wmi::rdLe32(gWifi.awdlTxFrameBuf + 32) == 1000);
    assert(opd2515_wmi::rdLe32(gWifi.awdlTxFrameBuf + 36) == 1000);
}

static void drainDisconnect() {
    opd2515_wifi_req_disconnect();
    runQueueStep();
}

static uint32_t resetAndDequeueJoin(uint8_t id) {
    gNet = {};
    queueJoin(id);
    runQueueStep();
    return gWifi.activeConnReq.gen;
}

static void testBlockedJoinDrain() {
    // A synchronous scan can finish without a single intervening worker tick.
    // A missed snapshot on return still gets its ordinary START budget.
    using R = opd_awdl_watch::Receipt;
    auto &r = opd_awdl_watch::receipt;
    const auto savedTime = nowMs;
    r = {};
    assert(r.pause(100 * R::Ms, 42, 5180) && r.beginStop(120 * R::Ms, true));
    r.stopped(true, 200 * R::Ms);
    r.systemRequest(R::Traffic, 164, 250 * R::Ms);
    gNet = {};
    queueJoin('A');
    nowMs = 2250;
    runQueueStep();
    assert(!r.wakeBlocked(2250 * R::Ms) && r.wakeAt == 250 * R::Ms);
    assert(!r.wakeBlocked(3749 * R::Ms) && r.wakeBlocked(3750 * R::Ms));
    r = {};
    nowMs = savedTime;
    const auto current = gWifi.activeConnReq;
    assert(activateJoinAfterDrain(gWifi, current.gen, [] { assert(false); }));
    gWifi.peerCreated = true;
    queueJoin('B');
    runQueueStep();
    const auto next = gWifi.activeConnReq;
    assert(!activateJoinAfterDrain(gWifi, next.gen, [] { gWifi.pendDisconnect = true; }));
    assert(gWifi.activeConnGen == current.gen);
    assert(retainJoinDuringClose(gWifi, next) && gWifi.pendConn.gen == next.gen);
    // A stalled close still has a chance to finish. Once recovery needs
    // Stage6, release just the serial wait and keep the request for recovery.
    const auto seq = gWifi.connDoneSeq;
    unsigned elapsed = 0;
    const auto result = waitForManualJoin(next.gen, [&] { return wifiManualJoinStatus(next.gen, seq); },
        [&](unsigned ms) { elapsed += ms; wifiYieldJoinWait(); });
    assert(elapsed == 50 && !result.gen && gWifi.connDoneSeq == seq && gWifi.pendConn.pending);
    queueJoin('C');
    const auto c = gWifi.pendConn.gen;
    assert(wifiManualJoinStatus(c, seq).gen == c && !wifiManualJoinStatus(next.gen, seq).gen);
    wifiYieldJoinWait(); // A new Stage6 waiter can also block the same recovery.
    assert(!wifiManualJoinStatus(c, seq).gen && gWifi.pendConn.pending && gWifi.pendConn.gen == c);
    assert(!retainJoinDuringClose(gWifi, next) && gWifi.pendConn.ssid[0] == 'C');
    opd2515_wifi_req_disconnect();
    assert(!retainJoinDuringClose(gWifi, next));
    gWifi.peerCreated = false;
    runQueueStep();

    // Recovery owns the one failure event for a retained replacement.
    // The previous connection's BSSID must not escape in that event.
    queueJoin('D');
    runQueueStep();
    const auto waiting = gWifi.activeConnReq;
    gWifi.pendDisconnect = true;
    assert(retainJoinDuringClose(gWifi, waiting));
    gNet.expectedJoinGen = waiting.gen;
    gNet.joinPending = true;
    gNet.assocDelivery.begin(true);
    const auto epoch = opd2515_wifi_net_begin_recovery();
    gWifi.pendConn.pending = false;
    onLinkLost(1);
    checkAssocEvent(true, kAssocFailed, nullptr);
    assert(!gNet.joinPending && gNet.down == 1);
    assert(gNet.recovery.finish(epoch, true, gNet.power, gNet.linkSuppressed));
    recoveryActive = false;
    drainDisconnect();
}

static void testJoinDrainOwnership() {
    enum Change { Keep, Replace, Cancel };
    for (auto change : {Keep, Replace, Cancel}) {
        const auto a = resetAndDequeueJoin('A');
        assert(activateJoinAfterDrain(gWifi, a, [] { assert(false); }));
        gWifi.vdevUp = change == Keep;
        gWifi.peerCreated = change == Replace;
        gWifi.vdevStarted = change == Cancel;
        queueJoin('B');
        runQueueStep();
        const auto b = gWifi.activeConnReq.gen;
        gNet.expectedJoinGen = b;
        gNet.joinPending = true;
        unsigned drains = 0;
        const bool activated = activateJoinAfterDrain(gWifi, b, [&] {
            ++drains;
            onLinkLost(1);  // A's callback must not consume B's waiter.
            assert(gNet.joinPending && !gNet.assoc && !gNet.down);
            assert(opd2515_wifi_get_active_join_gen() == a);
            if (change == Replace) queueJoin('C');
            if (change == Cancel) opd2515_wifi_req_disconnect();
        });
        assert(drains == 1 && activated == (change == Keep));
        assert(opd2515_wifi_get_active_join_gen() == (activated ? b : a));
        assert(opd2515_wifi_has_pending_connect() == (change == Replace));
        gWifi.vdevUp = gWifi.peerCreated = gWifi.vdevStarted = false;
        drainDisconnect();
    }
}

static void testSerialLeaveOrdering() {
    enum Case { Queued, Dequeued, Accepted };
    for (auto scenario : {Queued, Dequeued, Accepted}) {
        gNet = {};
        queueJoin('A');
        const auto a = opd2515_wifi_get_queued_join_gen();
        gNet.joinPending = true;
        gNet.expectedJoinGen = a;
        if (scenario != Queued) {
            runQueueStep();
            gWifi.activeConnGen = a;
        }
        if (scenario == Accepted) onConnectDone(OPD_WIFI_RES_ASSOC_ACCEPTED);
        assert(gNet.assoc == (scenario == Accepted ? 1u : 0u));
        serialLeave = true;
        opd2515_wifi_net_on_manual_leave();
        serialLeave = false;
        assert(!ioctlMutex && !gNet.joinPending && gNet.down == 1 && !opd2515_wifi_has_pending_connect());
        assert(!gNet.enterpriseAssocAccepted && !gNet.expectedJoinGen);
        assert(gNet.assoc == 1 && gNet.assocResult == kAssocFailed);
        opd2515_wifi_net_on_manual_leave();
        assert(gNet.assoc == 1 && gNet.assocResult == kAssocFailed);
        runQueueStep();
        queueJoin('B');
        assert(opd2515_wifi_get_queued_join_gen() != a);
        runQueueStep();
    }
}

static void testDisconnectOrdering() {
    queueJoin('A');
    opd2515_wifi_req_disconnect();
    assert(opd2515_wifi_teardown_pending() && !opd2515_wifi_has_pending_connect());
    runQueueStep();
    assert(!opd2515_wifi_teardown_pending() && started.empty());

    queueJoin('B'); // submitted after teardown
    runQueueStep();
    assert(started == "B" && !opd2515_wifi_has_pending_connect());

    opd2515_wifi_req_disconnect();
    queueJoin('C'); // submitted before teardown
    runQueueStep();
    assert(started == "BC" && !opd2515_wifi_has_pending_connect());

    gWifi.scanActive = gWifi.pendAbortScan = true;
    runQueueStep();
    assert(started == "BC" && opd2515_wifi_teardown_pending() && opd2515_wifi_has_pending_connect());
    runQueueStep();
    assert(started == "BCD" && !opd2515_wifi_has_pending_connect());
}

// #185 covers cancellation before dequeue. While SCANNING (< AUTH), SET 20
// can also replace a dequeued join without first requesting a disconnect.
static void testDirectedJoinCancellation() {
    enum class At { During, Completion, Stop };
    struct Request { bool disconnect; bool replace; };
    const Request actions[] = {{false, false}, {true, false}, {false, true}, {true, true}};
    for (At at : {At::During, At::Completion, At::Stop}) {
        for (auto action : actions) {
            started.clear();
            queueJoin('A');
            runQueueStep();
            const uint32_t gen = gWifi.activeConnReq.gen;
            assert(started == "A" && joinRequestCurrent(gen));
            auto inject = [&] {
                assert(!gWifi.mutex);
                if (action.disconnect) opd2515_wifi_req_disconnect();
                if (action.replace) queueJoin('B');
            };
            unsigned polls = 0, stops = 0;
            gWifi.scanActive = true;
            const bool current = waitForDirectedJoinScan(gen, gWifi.scanActive,
                [&](uint32_t ms) {
                    assert(ms == 5 && !gWifi.mutex);
                    ++polls;
                    if (at == At::Completion) gWifi.scanActive = false;
                    if (polls == 1 && at != At::Stop) inject();
                },
                [&](uint32_t ms) {
                    assert(ms == 500 && !gWifi.mutex);
                    ++stops;
                    if (at == At::Stop) inject();
                    gWifi.scanActive = false;
                });
            const bool cancelled = action.disconnect || action.replace;
            const bool early = at == At::Completion || (at == At::During && cancelled);
            assert(current == !cancelled);
            assert(polls == (early ? 1u : 900u));
            assert(stops == (at == At::Completion ? 0u : 1u));
            assert(!gWifi.scanActive);
            assert(opd2515_wifi_has_pending_connect() == action.replace);
            assert(opd2515_wifi_teardown_pending() == action.disconnect);
            runQueueStep();
            assert(started == (action.replace ? "AB" : "A"));
            assert(!opd2515_wifi_has_pending_connect() && !opd2515_wifi_teardown_pending());
        }
    }
}
// A replacement owns both the terminal callback and the serial wait. A's
// failure must not release B, including at non-zero generation wraparound.
static void testManualJoinOrdering() {
    for (uint32_t start : {0u, UINT32_MAX - 1u}) {
        gWifi.nextConnGen = start;
        queueJoin('A');
        runQueueStep();
        const uint32_t a = gWifi.activeConnReq.gen;
        queueJoin('B');
        const uint32_t b = opd2515_wifi_get_queued_join_gen();
        assert(b && b != a);
        uint32_t owner = b;
        const uint32_t prevSeq = gWifi.connDoneSeq;
        unsigned sleeps = 0;
        auto result = waitForManualJoin(b, [&] { return wifiManualJoinStatus(b, prevSeq); }, [&](uint32_t ms) {
            assert(ms == 50u && !gWifi.mutex && ++sleeps <= 2u);
            if (sleeps == 1) {
                gWifi.lastConnResult = OPD_WIFI_RES_FAIL;
                gWifi.doneConnGen = a;
                ++gWifi.connDoneSeq;
                assert(!takeManualJoin(owner, a) && !takeManualJoin(owner, 0) && owner == b);
                runQueueStep();
                assert(gWifi.activeConnReq.gen == b);
            } else {
                gWifi.lastConnResult = OPD_WIFI_RES_OK;
                gWifi.staState = OPD_STA_UP;
                gWifi.doneConnGen = b;
                ++gWifi.connDoneSeq;
                assert(takeManualJoin(owner, b) && !takeManualJoin(owner, b));
            }
        });
        assert(sleeps == 2 && result.gen == b && result.result == OPD_WIFI_RES_OK && result.state == OPD_STA_UP);
    }
    queueJoin('B');
    const uint32_t gen = opd2515_wifi_get_queued_join_gen(), seq = gWifi.connDoneSeq;
    auto read = [&] { return wifiManualJoinStatus(gen, seq); };
    unsigned elapsed = 0;
    auto timeout = waitForManualJoin(gen, read, [&](uint32_t ms) { elapsed += ms; });
    assert(elapsed == 12000 && timeout.gen == gen && timeout.result < 0);
    auto replaced = waitForManualJoin(gen, read, [](uint32_t) { queueJoin('C'); });
    assert(!replaced.gen && replaced.result < 0);
    opd2515_wifi_req_disconnect();
    queueJoin('D'); // D was accepted after the disconnect, before the worker drained it.
    const uint32_t d = opd2515_wifi_get_queued_join_gen();
    assert(wifiManualJoinStatus(d, seq).gen == d);
    opd2515_wifi_req_disconnect();
    assert(!wifiManualJoinStatus(d, seq).gen);
    runQueueStep();
}

static void testManualCancellationLifetime() {
    for (bool dequeued : {false, true}) {
        queueJoin('A');
        if (dequeued) runQueueStep();
        const uint32_t gen = opd2515_wifi_get_queued_join_gen();
        const uint32_t seq = gWifi.connDoneSeq;
        opd2515_wifi_req_disconnect();
        runQueueStep();
        assert(!opd2515_wifi_teardown_pending());
        assert(!wifiManualJoinStatus(gen, seq).gen);
    }
}

static void testManualInternalFailure() {
    queueJoin('A');
    runQueueStep();
    const auto gen = gWifi.activeConnReq.gen;
    const auto seq = gWifi.connDoneSeq;
    // Internal failure schedules cleanup along with its terminal result.
    gWifi.pendDisconnect = true;
    gWifi.lastConnResult = OPD_WIFI_RES_FAIL;
    gWifi.doneConnGen = gen;
    ++gWifi.connDoneSeq;
    // Even a matching completion cannot be read without the queue lock.
    IOLock *const lock = gWifi.lock;
    gWifi.lock = nullptr;
    const auto unavailable = wifiManualJoinStatus(gen, seq);
    gWifi.lock = lock;
    assert(!unavailable.gen && unavailable.result < 0 && unavailable.state == OPD_STA_IDLE);
    for (int n = 0; n < 2; ++n) {
        const auto result = wifiManualJoinStatus(gen, seq);
        assert(result.gen == gen && result.result == OPD_WIFI_RES_FAIL);
        runQueueStep();
    }
}

static void testIntermediateJoinOwnership() {
    queueJoin('A');
    runQueueStep();
    gWifi.activeConnGen = gWifi.activeConnReq.gen;
    const auto a = opd2515_wifi_get_active_join_gen();
    assert(acceptIntermediateJoin(a, a, true, false));
    assert(!acceptIntermediateJoin(a, a, true, true));  // already notified
    assert(!acceptIntermediateJoin(a, a, false, false));
    assert(hasJoinOwner(a, 0, true) && hasJoinOwner(a, a, false));
    assert(!hasJoinOwner(a, 0, false));
    queueJoin('B');
    const auto b = opd2515_wifi_get_queued_join_gen();
    assert(!acceptIntermediateJoin(a, a, true, false));
    assert(!acceptIntermediateJoin(a, b, true, false));
    assert(!hasJoinOwner(a, a, false) && hasJoinOwner(b, 0, true));
    opd2515_wifi_req_disconnect();
    runQueueStep();
    assert(!hasJoinOwner(b, b, true));
    assert(!acceptIntermediateJoin(b, b, true, false));
}

static void testPreparedJoinIdentity() {
    // The worker populated A's identity, then lost ownership before starting
    // it. An unmatched B must not inherit A's address in its result event.
    struct Identity {
        bool gotPeerCreateConf = true;
        uint32_t peerCreateStatus = 0u;
        uint8_t connBssid[6] = {2, 1, 2, 3, 4, 5};
        uint8_t connSsid[32] = {'A'};
        uint8_t connSsidLen = 1;
        uint16_t connFreqMhz = 5180;
        int16_t connRssiDbm = -45;
        // Opaque occupancy markers only. No live session material.
        uint8_t wpa2 = 1, sae = 1, saeRxState = 1, enterprisePmk[2] = {1, 1};
        uint16_t connAid = 1;
        bool connEnterprise = true, enterpriseMskPending = true, enterpriseMskReady = true;
        uint8_t connAkm = 0, enterpriseMskLen = 1;
        bool connPmf = true, connH2e = true, connHasAkmPsk = true;
        bool connHe = true, connHe160 = true, connHasHeCap = true, connVht80 = true;
        uint32_t connHeCap = 1, connHeOps = 1;
        uint8_t connBwMhz = 160;
        void checkCleared() const {
            assert(!wpa2 && !sae && !saeRxState && !enterprisePmk[0] && !enterprisePmk[1]);
            assert(!connAid && !connEnterprise && connAkm == opd2515_wpa2::kRsnAkmPsk);
            assert(!enterpriseMskPending && !enterpriseMskReady && !enterpriseMskLen);
            assert(!connPmf && !connH2e && !connHasAkmPsk);
            assert(!connHe && !connHe160 && !connHasHeCap && !connHeCap && !connHeOps);
            assert(connBwMhz == 20 && connVht80);
        }
    };
    enum At { Matched, KeysReady, Yielding };
    struct Action { bool disconnect, replace; };
    const Action actions[] = {{false, false}, {true, false}, {false, true}, {true, true}};
    for (auto at : {Matched, KeysReady, Yielding}) for (auto action : actions) {
        queueJoin('A');
        runQueueStep();
        const uint32_t gen = gWifi.activeConnReq.gen;
        Identity sta;
        clearPreparedJoin(sta); // A previous attempt may have exited before the final check.
        sta.checkCleared();
        assert(!sta.connBssid[5] && !sta.connSsid[0] && !sta.connSsidLen && !sta.connFreqMhz && !sta.connRssiDbm);
        sta = {};
        assert(!discardSupersededJoin(gen, sta));
        assert(sta.wpa2 && sta.sae && sta.connHe && sta.connBwMhz == 160);
        assert(sta.connBssid[5] == 5 && sta.connSsid[0] == 'A' && sta.connFreqMhz == 5180);
        // The hotspot must keep its channel and client if A has already been superseded.
        opd2515_ap::Core ap = {};
        ap.clients[0].state = opd2515_ap::kUp;
        ap.clients[0].fwPeer = true;
        memcpy(ap.clients[0].mac, sta.connBssid, 6);
        if (at != Matched) sta.connFreqMhz = 5745;
        uint32_t queued = gen;
        auto inject = [&] {
            assert(!gWifi.mutex);
            if (action.disconnect) opd2515_wifi_req_disconnect();
            if (action.replace) queueJoin('B');
            queued = opd2515_wifi_get_queued_join_gen();
        };
        std::string calls;
        bool paused = false;
        auto makeRoom = [&](uint32_t mhz) {
            assert(!gWifi.mutex);
            calls += 'R';
            paused = opd2515_ap::mustLeave(true, true, mhz, opd2515_ap::apChannel(5745), {});
        };
        auto yield = [&](const uint8_t *mac) {
            assert(!gWifi.mutex);
            calls += 'Y';
            if (!paused) assert(ap.yield(mac).dropPeer);
            if (at == Yielding) inject();
        };
        if (at == Matched) inject();
        if (prepareJoinChannel(gen, sta, makeRoom)) {
            if (at == KeysReady) inject();
            uint8_t cmd[0x2c];
            if (prepareJoinPeer(gen, sta, cmd, yield)) {
                assert(!sta.gotPeerCreateConf && sta.peerCreateStatus == 0xffu);
                assert(!memcmp(cmd + 8, sta.connBssid, 6));
                calls += 'P';
            }
        }
        if (!action.disconnect && !action.replace) {
            assert(calls == "RYP" && paused == (at == Matched));
            assert(ap.stats.gaveWay == (paused ? 0u : 1u));
            continue;
        }
        assert(!paused && calls == (at == Matched ? "" : at == KeysReady ? "R" : "RY"));
        assert(ap.count(opd2515_ap::kUp) == (at == Yielding ? 0u : 1u));
        sta.checkCleared();
        assert(opd2515_wifi_get_queued_join_gen() == queued && opd2515_wifi_teardown_pending() == action.disconnect);
        for (auto v : sta.connBssid) assert(!v);
        for (auto v : sta.connSsid) assert(!v);
        assert(!sta.connSsidLen && !sta.connFreqMhz && !sta.connRssiDbm);
        assert(opd2515_wifi_has_pending_connect() == action.replace);
        runQueueStep();
        if (action.replace) assert(gWifi.activeConnReq.ssid[0] == 'B');
    }
}

// 26C5035r event layout. Check the posted bytes, not the bridge's scratch object.
static void checkAssocEvent(bool modern, uint32_t result, const uint8_t *bssid) {
    assert(gNet.assoc == 1 && gNet.eventLen == (modern ? 548u : 0u));
    if (!modern) return;
    uint8_t expected[548] = {};
    memcpy(expected + 0x214, &result, sizeof(result));
    expected[0x218] = 1;
    if (bssid) {
        memcpy(expected, bssid, 6);
        memcpy(expected + 0x21c, bssid, 6);
    }
    assert(!memcmp(gNet.event, expected, sizeof(expected)));
}

static void testAssociationEventDuringRecovery() {
    // An enterprise acceptance already posted event 9. A pending ordinary
    // join still needs one failure. Both need a link-down indication.
    for (bool modern : {false, true}) for (bool accepted : {false, true}) {
        gNet.expectedJoinGen = gWifi.activeConnGen = resetAndDequeueJoin('A');
        gNet.assocDelivery.begin(modern);
        gNet.joinPending = true;
        if (accepted) onConnectDone(OPD_WIFI_RES_ASSOC_ACCEPTED);
        assert(gNet.assoc == (accepted ? 1u : 0u));
        const auto epoch = opd2515_wifi_net_begin_recovery();
        assert(recovering() && gNet.recovery.current(epoch));
        assert(gNet.unavailable == 1 && gNet.recovery.gone);
        onConnectDone(OPD_WIFI_RES_ASSOC_ACCEPTED); // late intermediate result
        assert(gNet.assoc == (accepted ? 1u : 0u));
        onLinkLost(1);
        // The nonzero status stub deliberately models a stale address during recovery.
        checkAssocEvent(modern, accepted ? kAssocOk : kAssocFailed, accepted ? currentBssid : nullptr);
        assert(gNet.down == 1 && gNet.assocResult == kAssocFailed);
        if (!accepted) assert(gNet.assocDelivery.query(gNet.assocResult) == kAssocFailed);
        assert(!gNet.joinPending && !gNet.enterpriseAssocAccepted);
        assert(gNet.recovery.finish(epoch, true, gNet.power, gNet.linkSuppressed));
        recoveryActive = false;
        drainDisconnect();
    }
}

static void testRejectedHandoff() {
    // The admission decision is made after the old connection has drained.
    auto admit = [](uint8_t id, bool modern) {
        IOLockLock(gNet.ioctlLock);
        int rc = opd2515_wifi_req_connect_ex(&id, 1, nullptr, nullptr, 0, false);
        finishJoinAdmission(rc, modern, false);
        IOLockUnlock(gNet.ioctlLock);
        return rc;
    };
    enum State { Waiting, Accepted, Lost, LiveUi, LiveManual, Replace };
    for (bool modern : {false, true}) for (auto state : {Waiting, Accepted, Lost, LiveUi, LiveManual, Replace}) {
        gNet = {};
        const uint8_t a = 'A';
        if (state == LiveManual) assert(opd2515_wifi_net_manual_join(&a, 1, nullptr, 0));
        else assert(admit(a, modern) == 0);
        runQueueStep();
        const auto gen = gWifi.activeConnGen = gWifi.doneConnGen = gWifi.activeConnReq.gen;
        if (state == Accepted) onConnectDone(OPD_WIFI_RES_ASSOC_ACCEPTED);
        if (state == Lost) {
            onLinkLost(1);
            checkAssocEvent(modern, kAssocFailed, currentBssid);
        }
        if (state != LiveUi && state != LiveManual) {
            opd2515_wifi_req_disconnect();
            onConnectDone(OPD_WIFI_RES_FAIL); // A is stale during B's drain.
            runQueueStep();
        }
        gWifi.dpReady = state == Replace;
        assert(admit('B', !modern) == (state == Replace ? 0 : ENETDOWN));
        if (state == Replace) {
            assert(gNet.joinPending && gNet.expectedJoinGen != gen && !gNet.assoc);
            runQueueStep();
        } else if (state == LiveUi || state == LiveManual) {
            assert(gNet.expectedJoinGen == gen && !gNet.assoc);
            assert(gNet.joinPending == (state == LiveUi));
            assert(gNet.manualJoinGen == (state == LiveManual ? gen : 0u));
        } else {
            assert(!gNet.joinPending && !gNet.expectedJoinGen && !gNet.manualJoinGen);
            assert(admit('B', !modern) == ENETDOWN);
            assert(gNet.assoc == 1); // No second event after acceptance, loss, or a retry.
        }
        gWifi.dpReady = true;
        if (state == Waiting) {
            checkAssocEvent(modern, kAssocFailed, nullptr);
            const uint8_t m = 'M';
            const auto serial = opd2515_wifi_net_manual_join(&m, 1, nullptr, 0);
            assert(serial);
            runQueueStep();
            gWifi.activeConnGen = gWifi.doneConnGen = serial;
            onConnectDone(OPD_WIFI_RES_OK);
            for (int i = 0; i < 2; ++i)
                assert(gNet.assocDelivery.query(gNet.assocResult) == (modern ? kAssocOk : kAssocFailed));
            assert(admit('C', !modern) == 0);
            gWifi.doneConnGen = gen;
            onConnectDone(OPD_WIFI_RES_FAIL);
            assert(gNet.joinPending && gNet.assoc == 1 && gNet.assocDelivery.query(gNet.assocResult) == kAssocPending);
        }
        opd2515_wifi_req_disconnect();
        runQueueStep();
    }
}

static void testUiCancellationDelivery() {
    enum Action { Cancel, PowerOff, AcceptedCancel, AcceptedTakeover };
    for (bool modern : {false, true}) for (auto action : {Cancel, PowerOff, AcceptedCancel, AcceptedTakeover}) {
        gNet = {};
        const bool accepted = action == AcceptedCancel || action == AcceptedTakeover;
        queueJoin('A');
        IOLockLock(gNet.ioctlLock);
        finishJoinAdmission(0, modern, false);
        IOLockUnlock(gNet.ioctlLock);
        if (accepted) {
            runQueueStep();
            gWifi.activeConnGen = gWifi.activeConnReq.gen;
            onConnectDone(OPD_WIFI_RES_ASSOC_ACCEPTED);
            assert(gNet.assoc == 1 && gNet.assocResult == kAssocOk);
        }
        if (action != AcceptedTakeover) {
            IOLockLock(gNet.ioctlLock);
            gNet.power = action != PowerOff;
            disconnectUser();
            IOLockUnlock(gNet.ioctlLock);
            runQueueStep();
        }
        const uint8_t id = 'B';
        const auto b = opd2515_wifi_net_manual_join(&id, 1, nullptr, 0);
        assert(b && gNet.assocResult == kAssocFailed && !gNet.joinPending);
        checkAssocEvent(modern, accepted ? kAssocOk : kAssocFailed, accepted ? currentBssid : nullptr);
        runQueueStep();
        gWifi.activeConnGen = gWifi.doneConnGen = b;
        onConnectDone(OPD_WIFI_RES_OK);
        assert(gNet.assoc == 1 && gNet.assocResult == kAssocOk);
        if (!accepted)
            assert(gNet.assocDelivery.query(gNet.assocResult) == (modern ? kAssocOk : kAssocFailed));
        queueJoin('C');
        IOLockLock(gNet.ioctlLock);
        finishJoinAdmission(0, !modern, false);
        assert(gNet.assocDelivery.query(gNet.assocResult) == kAssocPending);
        disconnectUser();
        IOLockUnlock(gNet.ioctlLock);
        runQueueStep();
    }
}

static bool detached() {
    IOLockLock(gWifi.lock);
    const bool result = wifiAwdlDetachedLocked();
    IOLockUnlock(gWifi.lock);
    return result;
}

static void testDetachedAfterRejectedJoin() {
    const auto saved = gWifi;
    const auto before = started;
    gWifi.staState = OPD_STA_IDLE;
    gWifi.vdevStarted = gWifi.vdevUp = gWifi.peerCreated = false;
    gWifi.staClose = {};
    gWifi.awdlFreqMhz = 5745;
    assert(detached());
    queueJoin('A');
    assert(!detached());
    runQueueStep();
    assert(started == before + 'A');
    gWifi.connFreqMhz = 5180; // failed candidate is still available to the callback
    assert(detached());
    gWifi.staState = OPD_STA_SCANNING;
    assert(detached());
    gWifi.staState = OPD_STA_IDLE;
    gWifi.awdlStaMhz = 5180;
    assert(!detached());
    opd2515_wifi_req_disconnect();
    assert(!detached());
    runQueueStep();
    assert(detached() && !gWifi.awdlStaMhz);
    opd2515_wifi_req_disconnect();
    assert(!detached()); // no published frequency, but leave is still queued
    runQueueStep();
    assert(detached());
    gWifi.staState = OPD_STA_UP;
    gWifi.vdevStarted = gWifi.vdevUp = gWifi.peerCreated = true;
    gWifi.awdlStaMhz = gWifi.connFreqMhz = 5180;
    assert(!detached());
    gWifi.awdlStaMhz = gWifi.connFreqMhz = gWifi.awdlFreqMhz;
    assert(!detached());
    gWifi = saved;
    started = before;
}

static void testSerialCancelQuery() {
    const struct { int result; uint32_t query; } cases[] = {
        {OPD_WIFI_RES_OK, kAssocOk}, {OPD_WIFI_RES_TIMEOUT, kAssocTimeout},
        {OPD_WIFI_RES_BAD_KEY, kAssocBadKey},
    };
    enum Cancel { Replace, Leave, Recovery };
    for (bool modern : {false, true}) for (auto cancel : {Replace, Leave, Recovery}) for (const auto &entry : cases) {
        gNet = {};
        gNet.assocDelivery.begin(modern);
        memset(&gNet.assocEvTmp, 0xa5, sizeof(gNet.assocEvTmp));
        queueJoin('A');
        gNet.expectedJoinGen = opd2515_wifi_get_queued_join_gen();
        gNet.joinPending = true;
        if (cancel == Leave) {
            opd2515_wifi_net_on_manual_leave();
            runQueueStep();
        } else if (cancel == Recovery) {
            runQueueStep();
            gWifi.activeConnGen = gWifi.activeConnReq.gen;
            const auto epoch = opd2515_wifi_net_begin_recovery();
            onLinkLost(1);
            assert(gNet.recovery.finish(epoch, true, gNet.power, gNet.linkSuppressed));
            recoveryActive = false;
            checkAssocEvent(modern, kAssocFailed, nullptr);
        }
        const uint8_t id = 'B';
        const auto b = opd2515_wifi_net_manual_join(&id, 1, nullptr, 0);
        assert(b && gNet.assoc == 1 && gNet.assocResult == kAssocFailed);
        checkAssocEvent(modern, kAssocFailed, nullptr);
        runQueueStep();
        gWifi.activeConnGen = gWifi.doneConnGen = b;
        onConnectDone(entry.result);
        assert(gNet.assoc == 1 && uint32_t(gNet.assocResult) == entry.query);
        checkAssocEvent(modern, kAssocFailed, nullptr);
        // Modern notifications carry their own value. Legacy readers may
        // first ask after B has finished, and can read the result twice.
        for (int i = 0; i < 2; ++i)
            assert(gNet.assocDelivery.query(gNet.assocResult) == (modern ? entry.query : kAssocFailed));
        IOLockLock(gNet.ioctlLock);
        queueJoin('C');
        finishJoinAdmission(0, !modern, false);
        IOLockUnlock(gNet.ioctlLock);
        assert(gNet.assocDelivery.query(gNet.assocResult) == kAssocPending);
        runQueueStep();
        gWifi.activeConnGen = gWifi.doneConnGen = gWifi.activeConnReq.gen;
        onConnectDone(OPD_WIFI_RES_BAD_KEY);
        assert(gNet.assoc == 2 && gNet.assocDelivery.query(gNet.assocResult) == kAssocBadKey);
    }
}

static void leaveCompletedJoin(int result, int afterLeave) {
    assert(!gNet.joinPending && gNet.assocResult == result);
    const auto events = gNet.assoc;
    for (int i = 0; i < 2; ++i) {
        opd2515_wifi_net_on_manual_leave();
        // Leave clears success to the baseline GET value (0). It must not
        // replace an error or send a second association result.
        assert(gNet.assocResult == afterLeave && gNet.assoc == events);
        runQueueStep();
        assert(!opd2515_wifi_teardown_pending() && gNet.assocResult == afterLeave);
    }
}

static void testJoinTimeoutDrain() {
    for (const uint32_t start : {0u, UINT32_MAX}) for (bool completed : {false, true}) {
        gNet = {};
        const uint8_t b = 'B';
        const uint32_t gen = opd2515_wifi_net_manual_join(&b, 1, nullptr, 0);
        assert(gen);
        runQueueStep();
        gWifi.activeConnGen = gen;
        gWifi.connDoneSeq = start;
        gWifi.doneConnGen = gen; // An old numeric match alone is not a new completion.
        gWifi.lastConnResult = OPD_WIFI_RES_FAIL;
        bool drained = false;
        if (completeJoinTimeoutAfterDrain(gWifi, [&] {
                assert(!drained);
                drained = true;
                if (completed) {
                    gWifi.lastConnResult = OPD_WIFI_RES_BAD_KEY;
                    gWifi.doneConnGen = gen;
                    ++gWifi.connDoneSeq;
                    onConnectDone(OPD_WIFI_RES_BAD_KEY);
                }
            })) onConnectDone(OPD_WIFI_RES_TIMEOUT);
        assert(drained && gWifi.connDoneSeq == start + 1u && gWifi.doneConnGen == gen);
        assert(wifiManualJoinStatus(gen, start).result == (completed ? OPD_WIFI_RES_BAD_KEY : OPD_WIFI_RES_TIMEOUT));
        assert(gNet.assocResult == (completed ? kAssocBadKey : kAssocTimeout));
        assert(gNet.linkOff == 1 && !gNet.manualJoinGen && !gNet.assoc);
        opd2515_wifi_req_disconnect();
        runQueueStep();
    }
}

static void testTerminalJoinOwnership() {
    // A final result may be delivered during timeout teardown. A later
    // timeout for that same generation has no waiter left to complete.
    for (bool modern : {false, true}) for (bool manual : {false, true}) {
        gNet.expectedJoinGen = gWifi.activeConnGen = gWifi.doneConnGen = resetAndDequeueJoin('A');
        gNet.assocDelivery.begin(modern);
        gNet.joinPending = true;
        if (manual) {
            onConnectDone(OPD_WIFI_RES_OK);
            const uint8_t b = 'B';
            assert(opd2515_wifi_net_manual_join(&b, 1, nullptr, 0));
            runQueueStep();
            gWifi.activeConnGen = gWifi.doneConnGen = gWifi.activeConnReq.gen;
        }
        onConnectDone(OPD_WIFI_RES_BAD_KEY);
        assert(gNet.assoc == 1 && gNet.linkOff == 1 && gNet.assocResult == kAssocBadKey);
        onConnectDone(OPD_WIFI_RES_TIMEOUT);
        assert(gNet.assocDelivery.query(gNet.assocResult) == kAssocBadKey);
        assert(gNet.linkOff == 1 && !gNet.joinPending && !gNet.manualJoinGen);
        checkAssocEvent(modern, manual ? kAssocOk : kAssocBadKey, currentBssid);
        drainDisconnect();
    }
}

static void testRealCompletionAndManualJoin() {
    gNet = {};
    gWifi.staState = OPD_STA_IDLE;
    queueJoin('A');
    runQueueStep();
    const auto a = gWifi.activeConnReq.gen;
    gWifi.activeConnGen = gNet.expectedJoinGen = a;
    gNet.joinPending = true;
    const uint8_t id = 'B';
    gNet.recovery.sleep = OpdWifiRecovery::Sleeping;
    assert(!opd2515_wifi_net_manual_join(&id, 1, nullptr, 0));
    gNet.recovery.sleep = OpdWifiRecovery::Awake;
    gWifi.dpReady = false;
    assert(!opd2515_wifi_net_manual_join(&id, 1, nullptr, 0));
    gWifi.dpReady = true;
    assert(gNet.expectedJoinGen == a && gNet.joinPending && !gNet.assoc && !gNet.manualJoinGen);
    const auto seq = gWifi.connDoneSeq;
    const auto b = opd2515_wifi_net_manual_join(&id, 1, nullptr, 0);
    assert(b && b != a && gNet.expectedJoinGen == b && gNet.manualJoinGen == b);
    assert(gNet.assoc == 1 && !gNet.joinPending);
    gWifi.doneConnGen = a;
    onConnectDone(OPD_WIFI_RES_FAIL);
    onConnectDone(OPD_WIFI_RES_OK);
    assert(gNet.manualJoinGen == b && !gNet.linkUp && gNet.assoc == 1);
    runQueueStep();
    gWifi.activeConnGen = gWifi.doneConnGen = b;
    gWifi.lastConnResult = OPD_WIFI_RES_OK;
    gWifi.staState = OPD_STA_UP;
    ++gWifi.connDoneSeq;
    onConnectDone(OPD_WIFI_RES_OK);
    assert(gNet.linkUp == 1 && gNet.connectionId == 1 && !gNet.manualJoinGen && gNet.assoc == 1);
    assert(wifiManualJoinStatus(b, seq).result == OPD_WIFI_RES_OK);
    leaveCompletedJoin(kAssocOk, kAssocPending);
    gNet = {};
    gWifi.staState = OPD_STA_IDLE;
    queueJoin('C');
    runQueueStep();
    gNet.expectedJoinGen = gWifi.activeConnGen = gWifi.activeConnReq.gen;
    gNet.joinPending = true;
    onConnectDone(OPD_WIFI_RES_ASSOC_ACCEPTED);
    onConnectDone(OPD_WIFI_RES_ASSOC_ACCEPTED);
    assert(gNet.assoc == 1 && gNet.joinPending && !gNet.linkUp);
    gWifi.doneConnGen = gWifi.activeConnGen;
    onConnectDone(OPD_WIFI_RES_OK);
    assert(gNet.linkUp == 1 && gNet.assoc == 1 && !gNet.joinPending);
    leaveCompletedJoin(kAssocOk, kAssocPending);

    const struct { int result, before, after; } cases[] = {
        {OPD_WIFI_RES_OK, kAssocOk, kAssocPending},
        {OPD_WIFI_RES_BAD_KEY, kAssocBadKey, kAssocBadKey},
        {OPD_WIFI_RES_TIMEOUT, kAssocTimeout, kAssocTimeout},
    };
    for (const auto &entry : cases) {
        gNet = {};
        queueJoin('D');
        runQueueStep();
        gNet.expectedJoinGen = gWifi.activeConnGen = gWifi.doneConnGen = gWifi.activeConnReq.gen;
        gNet.joinPending = true;
        onConnectDone(entry.result);
        assert(gNet.assoc == 1);
        checkAssocEvent(true, entry.before, currentBssid);
        leaveCompletedJoin(entry.before, entry.after);
    }
}
} // namespace wifi_queue_test

uint64_t opd_awdl_watch::timestamp() { return wifi_queue_test::nowMs * Receipt::Ms; }

static void testJoinBssSelection() {
    constexpr uint64_t now = 400000;
    assert(bssIsFresh(now, now - 60000));
    assert(!bssIsFresh(now, now - 60001));
    assert(!bssIsFresh(100, 0));
    assert(!bssIsFresh(now, now + 1, UINT64_MAX));

    const uint8_t ssid[] = {'a', 0, 'p'};
    const uint8_t target[] = {0x02, 1, 2, 3, 4, 5};
    Opd2515WifiBss aps[2] = {};
    auto &b = aps[0];
    auto &a = aps[1];
    memcpy(a.ssid, ssid, sizeof(ssid));
    a.ssidLen = sizeof(ssid);
    memcpy(a.bssid, target, sizeof(target));
    a.freqMhz = 2417;
    a.rssiDbm = -87;
    a.lastSeenMs = now - 100;
    b = a;
    b.bssid[5]++;
    b.freqMhz = 5240;
    b.rssiDbm = -82;
    b.lastSeenMs = now - 358000;

    // 26C5035r JOIN trace: the 358 s old 5 GHz BSS must lose to a fresh, weaker AP.
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 1);
    b.lastSeenMs = now;
    b.rssiDbm = -55;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == 1);
    assert(selectJoinBss(aps, 1, ssid, sizeof(ssid), target, now) == -1);
    a.lastSeenMs = now - 60001;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == -1);
    b.lastSeenMs = now - 60001;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == -1);

    // A directed scan refreshes the target with a hidden beacon. Only a pinned JOIN can use it.
    a.lastSeenMs = now;
    a.ssidLen = 0;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == 1);
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == -1);
    a.ssidLen = 1;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == -1);
    a.ssidLen = sizeof(ssid);
    a.ssid[2] = 'x'; // Mismatch after an embedded NUL.
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == -1);
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == -1);

    // Equal scores (-72 + 25 vs -47) favor the newer BSS regardless of cache order.
    a.ssid[2] = 'p';
    a.rssiDbm = -47;
    b.freqMhz = 5000;
    b.rssiDbm = -72;
    b.lastSeenMs = now - 1;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 1);
    a.lastSeenMs = now - 60000;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 0);
    b.freqMhz = 4999;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 1);
    b.freqMhz = 5240;
    b.rssiDbm = -73;
    a.rssiDbm = -50;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 1);
}

static void testScanCacheRefresh() {
    static_assert(kEvScanDone == 10 && kEvScanCacheUpdated == 15, "26C5035r event codes");
    ScanCacheRefresh r = {};
    r.noteBss(); // unrelated beacon outside a sweep
    assert(!r.finish(1, true));
    r.begin(1);
    assert(!r.finish(1, true)); // no BSS refreshed
    r.begin(2);
    r.noteBss();
    r.noteBss(); // same BSS or several BSS, one event
    assert(!r.finish(1, true)); // stale completion
    assert(r.finish(2, true));
    assert(!r.finish(2, true));
    r.begin(3);
    r.noteBss();
    assert(!r.finish(3, false));
    assert(!r.finish(3, true));
    r.begin(4);
    r.noteBss();
    r.cancel(); // power off, abort, timeout or recovery
    r.noteBss();
    assert(!r.finish(4, true));
    r.begin(5);
    r.noteBss();
    r.begin(6);
    assert(!r.finish(6, true));
}

static void testScanCoverage() {
    ScanCoverage h = {};
    const uint32_t ch1[] = {2412};
    const uint32_t ch11[] = {2462};
    const uint32_t pair[] = {2462, 2412};
    const uint32_t lowBand[] = {2412, 2437, 2462};
    const uint32_t high[] = {5180, 5805};
    const uint32_t unknown[] = {9999};
    h.begin(ch1, 1, true);
    assert(!h.covers(ch1, 1, 101)); // queued or in progress
    h.finish(true, 105);
    assert(h.covers(ch1, 1, 106));
    assert(!h.covers(ch11, 1, 106)); // same band is not enough
    assert(!h.covers(pair, 2, 106));
    assert(!h.covers(nullptr, 0, 106)); // wildcard full sweep
    h.begin(ch11, 1, false); // directed probe or passive
    h.finish(true, 107);
    assert(!h.covers(ch11, 1, 108));
    h.begin(ch11, 1, true);
    h.finish(false, 109); // WMI failure, cancellation, timeout
    h.finish(true, 110);  // late completion cannot resurrect the cancelled sweep
    assert(!h.covers(ch11, 1, 111));
    h.begin(ch11, 1, true);
    h.finish(true, 112);
    assert(h.covers(pair, 2, 113));
    assert(!h.covers(lowBand, 3, 113));
    assert(!h.covers(high, 2, 113));
    assert(!h.covers(ch11, 1, 111)); // clock went backwards
    assert(h.covers(pair, 2, 20104));
    assert(!h.covers(pair, 2, 20105));
    assert(h.covers(ch11, 1, 20105));
    h.begin(kDefaultScanFreqs, kDefaultScanFreqCount, true);
    h.clear(); // power off or cache invalidated during scan
    h.finish(true, 21000);
    assert(!h.covers(ch11, 1, 21001));
    h.begin(kDefaultScanFreqs, kDefaultScanFreqCount, true);
    h.finish(true, 22000);
    assert(h.covers(nullptr, 0, 22001));
    assert(h.covers(lowBand, 3, 22001) && h.covers(high, 2, 22001));
    assert(!h.covers(unknown, 1, 22001));
    assert(!h.covers(nullptr, 1, 22001));
    assert(!h.covers(ch1, kScanMaxFreqs + 1, 22001));
    h.clear();
    assert(!h.covers(nullptr, 0, 22001));
}

static void testKickoutFailover() {
    constexpr uint8_t ssid[] = "TLYT-Office";
    constexpr uint8_t len = sizeof(ssid) - 1;
    constexpr uint64_t seen = 100000, loss = seen + 100;
    Opd2515WifiBss aps[2] = {};
    for (auto &ap : aps) {
        ap.bssid[0] = 0x02;
        memcpy(ap.ssid, ssid, len);
        ap.ssidLen = len;
        ap.freqMhz = 5220;
        ap.channel = 44;
        ap.lastSeenMs = seen;
    }
    auto &lost = aps[0];
    lost.bssid[4] = 0xe3;
    lost.bssid[5] = 0xb1;
    lost.rssiDbm = -49;
    aps[1].bssid[4] = 0xc8;
    aps[1].bssid[5] = 0x11;
    aps[1].rssiDbm = -73;
    const uint8_t probe[] = {0, len, 'T','L','Y','T','-','O','f','f','i','c','e', 3, 1, 44};
    memcpy(lost.ie, probe, sizeof(probe));
    lost.ieLen = sizeof(probe);

    assert(selectJoinBss(aps, 2, ssid, len, nullptr, loss) == 0);
    assert(invalidateBssEntry(lost, 5220, loss));
    assert(!bssIsFresh(loss, lost));
    assert(selectBssEvictionSlot(aps, 2, nullptr, loss) == 1);
    assert(selectBssEvictionSlot(aps, 2, lost.bssid, loss) == 1);
    const unsigned retryAges[] = {3387, 5344, 11186, 13124, 15666, 17619};
    for (unsigned age : retryAges) {
        assert(selectJoinBss(aps, 2, ssid, len, nullptr, seen + age) == 1);
        assert(selectJoinBss(aps, 2, ssid, len, lost.bssid, seen + age) == -1);
    }

    // A hard pin misses until the directed scan finds the AP on channel 60.
    uint8_t cmd[512] = {};
    assert(buildWmiStartScanCmd(cmd, sizeof(cmd), 7, 0, kDefaultScanFreqs, kDefaultScanFreqCount, ssid, len));
    const auto *ssidTlv = cmd + 0xb0 + kDefaultScanFreqCount * 4 + 4;
    assert(opd2515_wmi::rdLe32(ssidTlv) == len && !memcmp(ssidTlv + 4, ssid, len));
    bool scans5300 = false;
    for (unsigned i = 0; i < kDefaultScanFreqCount; ++i)
        if (opd2515_wmi::rdLe32(cmd + 0xb0 + i * 4) == 5300) scans5300 = true;
    assert(scans5300);
    const uint8_t hidden[] = {0, 0, 3, 1, 60, 61, 1, 60};
    const BssObservation rx = {-51, 100, 0x11, 5, nullptr, 0, hidden, sizeof(hidden), false};
    const auto ch = resolveBssChannelFromIes(hidden, sizeof(hidden), 5300);
    const auto scanMs = seen + 17620;
    assert(updateBssObservation(lost, ch, rx, scanMs));
    assert(lost.freqMhz == 5300 && lost.channel == 60 && bssIsFresh(scanMs, lost));
    assert(lost.ieLen == sizeof(hidden) && !memcmp(lost.ie, hidden, sizeof(hidden)));
    assert(lost.ssidLen == len && !memcmp(lost.ssid, ssid, len));
    assert(selectJoinBss(aps, 2, ssid, len, lost.bssid, scanMs) == 0);

    // A late failure for ch 44 must preserve the beacon already learned on ch 60.
    assert(!invalidateBssEntry(lost, 5220, scanMs + 1));
    assert(lost.freqMhz == 5300 && lost.channel == 60 && lost.lastSeenMs == scanMs);
    assert(lost.ieLen == sizeof(hidden) && !memcmp(lost.ie, hidden, sizeof(hidden)));
    assert(selectJoinBss(aps, 2, ssid, len, lost.bssid, scanMs + 1) == 0);

    // A row lacking a frequency must drop old HT Operation IEs before hidden RX.
    lost.freqMhz = 0;
    assert(invalidateBssEntry(lost, 5220, scanMs + 2));
    assert(lost.freqMhz == 5220 && lost.channel == 44 && lost.ieLen == 0);
    const uint8_t ht44[] = {0, 0, 61, 1, 44};
    const BssObservation same = {-52, 100, 0x11, 5, nullptr, 0, ht44, sizeof(ht44), false};
    assert(updateBssObservation(lost, resolveBssChannelFromIes(ht44, sizeof(ht44), 5220), same, scanMs + 102));
    assert(lost.freqMhz == 5220 && lost.channel == 44 && !bssNeedsRevalidation(lost));
    assert(lost.ieLen == sizeof(ht44) && !memcmp(lost.ie, ht44, sizeof(ht44)));
    assert(lost.ssidLen == len && !memcmp(lost.ssid, ssid, len));
}

static void testFullCacheRevalidationGuard() {
    constexpr uint64_t loss = 100000;
    std::vector<Opd2515WifiBss> aps(kBssCacheMax);
    for (unsigned i = 0; i < aps.size(); ++i) {
        aps[i].bssid[0] = 0x02;
        aps[i].bssid[5] = static_cast<uint8_t>(i);
        aps[i].lastSeenMs = loss - 1;
        aps[i].rssiDbm = -50;
    }
    auto &lost = aps[0];
    assert(invalidateBssEntry(lost, 5220, loss));
    aps[7].rssiDbm = -95;
    assert(selectBssEvictionSlot(aps.data(), kBssCacheMax, nullptr, loss - 1) == 7);
    // IDLE has no pin. Insert another BSSID, then replay delayed ch 44 RX.
    const auto slot = selectBssEvictionSlot(aps.data(), kBssCacheMax, nullptr, loss + 40);
    assert(slot == 7);
    aps[slot] = {};
    aps[slot].bssid[0] = 0x06;
    const uint8_t ies[] = {0, 1, 'X', 61, 1, 44};
    const BssObservation rx = {-45, 100, 0x11, 5, ies + 2, 1, ies, sizeof(ies), false};
    const auto ch = resolveBssChannelFromIes(ies, sizeof(ies), 5220);
    assert(updateBssObservation(aps[slot], ch, rx, loss + 40));
    assert(!updateBssObservation(lost, ch, rx, loss + 41));
    assert(bssNeedsRevalidation(lost) && lost.lastSeenMs == loss);
    assert(selectBssEvictionSlot(aps.data(), kBssCacheMax, nullptr, loss + 99) != 0);
    assert(selectBssEvictionSlot(aps.data(), kBssCacheMax, nullptr, loss + 100) == 0);
    lost.lastSeenMs = 0;
    assert(selectBssEvictionSlot(aps.data(), kBssCacheMax, nullptr, loss + 100) != 0);
    // A pin plus 255 guarded rows leaves no victim, even for a new BSSID.
    lost.lastSeenMs = loss;
    for (unsigned i = 1; i < aps.size() - 1; ++i) assert(invalidateBssEntry(aps[i], 5220, loss));
    assert(selectBssEvictionSlot(aps.data(), kBssCacheMax, aps.back().bssid, loss + 40) == -1);
    assert(invalidateBssEntry(aps.back(), 5220, loss));
    assert(selectBssEvictionSlot(aps.data(), kBssCacheMax, nullptr, loss + 40) == -1);
    assert(!updateBssObservation(lost, ch, rx, loss + 41));
    assert(bssNeedsRevalidation(lost) && lost.lastSeenMs == loss);
    assert(selectBssEvictionSlot(aps.data(), kBssCacheMax, nullptr, loss + 100) >= 0);
}

static void testBssRevalidationGuard() {
    constexpr uint64_t loss = 100000;
    const uint8_t ies[] = {0, 1, 'X', 61, 1, 44};
    const BssObservation rx = {-45, 100, 0x11, 5, ies + 2, 1, ies, sizeof(ies), false};
    Opd2515WifiBss ap = {};
    ap.lastSeenMs = 1;
    ap.freqMhz = 5220;
    assert(invalidateBssEntry(ap, 5220, loss));
    assert(!invalidateBssEntry(ap, 5220, loss + 90)); // duplicate KICKOUT
    assert(ap.lastSeenMs == loss && bssNeedsRevalidation(ap));
    const auto same = resolveBssChannelFromIes(ies, sizeof(ies), 0);
    const auto bleed = resolveBssChannelFromIes(ies, sizeof(ies), 5240);
    const auto early = evaluateBssCacheUpdate(ap.freqMhz, ap.lastSeenMs, ap.ieLen, same, loss + 99,
                                              bssNeedsRevalidation(ap), sizeof(ies));
    assert(early.suppressedRevalidate && !early.clearRevalidate);
    assert(!early.acceptFreq && !early.acceptRssi && !early.acceptIe);
    assert(!updateBssObservation(ap, same, rx, loss - 1));
    assert(!updateBssObservation(ap, same, rx, loss + 99));
    assert(!updateBssObservation(ap, {}, rx, loss + 100));
    assert(!updateBssObservation(ap, bleed, rx, loss + kBssCacheMaxAgeMs + 1));
    assert(bssNeedsRevalidation(ap) && ap.lastSeenMs == loss && ap.freqMhz == 5220);
    assert(!ap.ssidLen && !ap.ieLen && !ap.secFlags && !ap.rssiDbm);
    assert(updateBssObservation(ap, same, rx, loss + 100));
    assert(bssIsFresh(loss + 100, ap) && ap.rssiDbm == -45 && ap.ieLen == sizeof(ies));

    // A truncated first IE has no complete TLVs, even on an empty cache row.
    const uint8_t truncated[] = {3, 1};
    const BssObservation bad = {-29, 100, 0x11, 5, nullptr, 0, truncated, sizeof(truncated), false};
    const auto moved = resolveBssChannelFromIes(truncated, sizeof(truncated), 5300);
    assert(invalidateBssEntry(ap, 5220, loss + 200));
    assert(!updateBssObservation(ap, moved, bad, loss + 200));
    assert(ap.freqMhz == 5220 && bssNeedsRevalidation(ap) && !memcmp(ap.ie, ies, sizeof(ies)));
    ap.ieLen = 0;
    assert(!updateBssObservation(ap, moved, bad, loss + 200));
    const uint8_t valid[] = {3, 1, 60};
    const BssObservation good = {-29, 100, 0x11, 5, nullptr, 0, valid, sizeof(valid), false};
    const auto validMove = resolveBssChannelFromIes(valid, sizeof(valid), 5300);
    assert(updateBssObservation(ap, validMove, good, loss + 200));
    assert(ap.freqMhz == 5300 && ap.channel == 60 && !bssNeedsRevalidation(ap));
}

static void testBssGuardAfterChannelMove() {
    constexpr uint64_t loss = 100000;
    const uint8_t ies44[] = {0, 1, 'X', 61, 1, 44};
    const uint8_t ies60[] = {0, 1, 'X', 61, 1, 60};
    const BssObservation oldRx = {-45, 100, 0x11, 5, ies44 + 2, 1, ies44, sizeof(ies44), false};
    const BssObservation newRx = {-60, 100, 0x11, 5, ies60 + 2, 1, ies60, sizeof(ies60), false};
    const auto ch44 = resolveBssChannelFromIes(ies44, sizeof(ies44), 5220);
    const auto ch60 = resolveBssChannelFromIes(ies60, sizeof(ies60), 5300);
    const auto bleed44 = resolveBssChannelFromIes(ies44, sizeof(ies44), 5240);
    const auto bleed60 = resolveBssChannelFromIes(ies60, sizeof(ies60), 5320);
    Opd2515WifiBss ap = {};
    ap.bssid[0] = 0x02;
    assert(updateBssObservation(ap, ch44, oldRx, loss - 1));
    assert(invalidateBssEntry(ap, 5220, loss));
    assert(updateBssObservation(ap, ch60, newRx, loss + 2));
    assert(ap.freqMhz == 5300 && selectJoinBss(&ap, 1, newRx.ssid, 1, ap.bssid, loss + 2) == 0);

    const auto moved = ap;
    assert(!updateBssObservation(ap, ch44, oldRx, loss + 3));
    assert(!updateBssObservation(ap, bleed44, oldRx, loss + 3));
    assert(!memcmp(&ap, &moved, sizeof(ap)));

    // Suppressed bleed on the new channel must not spend the guard twice.
    assert(updateBssObservation(ap, bleed60, newRx, loss + 20));
    assert(ap.lastSeenMs == loss + 2);
    assert(updateBssObservation(ap, ch60, newRx, loss + 50));
    assert(ap.lastSeenMs == loss + 50);
    assert(!updateBssObservation(ap, ch44, oldRx, loss + 99));
    assert(ap.freqMhz == 5300 && ap.rssiDbm == -60 && ap.lastSeenMs == loss + 50);
    assert(selectBssEvictionSlot(&ap, 1, nullptr, loss + 99) == -1);
    assert(selectBssEvictionSlot(&ap, 1, nullptr, loss + 100) == 0);
    auto viaBleed = ap;
    assert(updateBssObservation(viaBleed, bleed44, oldRx, loss + 100));
    assert(viaBleed.freqMhz == 5220 && viaBleed.channel == 44);
    assert(updateBssObservation(ap, ch44, oldRx, loss + 100));
    assert(ap.freqMhz == 5220 && ap.channel == 44 && ap.rssiDbm == -45);

    // A second loss on ch 60 leaves ch 44 guarded until +100 ms and ch 60 until +170 ms.
    auto twice = moved;
    assert(invalidateBssEntry(twice, 5300, loss + 70));
    assert(!updateBssObservation(twice, ch44, oldRx, loss + 85));
    assert(!updateBssObservation(twice, ch60, newRx, loss + 85));
    assert(selectJoinBss(&twice, 1, oldRx.ssid, 1, twice.bssid, loss + 85) == -1);
    assert(!updateBssObservation(twice, ch44, oldRx, loss + 99));
    assert(selectJoinBss(&twice, 1, oldRx.ssid, 1, twice.bssid, loss + 99) == -1);
    assert(twice.failedFreqMhz == 5220 && twice.failedGuardRemMs == 30 && twice.lastSeenMs == loss + 70);
    assert(updateBssObservation(twice, ch44, oldRx, loss + 100));
    assert(twice.freqMhz == 5220 && selectJoinBss(&twice, 1, oldRx.ssid, 1, twice.bssid, loss + 100) == 0);
    assert(twice.failedFreqMhz == 5300 && twice.failedGuardRemMs == 70);
    assert(!updateBssObservation(twice, ch60, newRx, loss + 169));
    assert(updateBssObservation(twice, ch60, newRx, loss + 170));
    assert(twice.freqMhz == 5300 && !twice.failedFreqMhz && !twice.failedGuardRemMs);
}

static void testPowersave() {
    static constexpr uint32_t kStock[][2] = {{4u, 0u}, {6u, 0u}, {3u, 200u}, {13u, 1u}, {12u, 0u}, {0u, 0u}, {1u, 1u}, {2u, 0u}};   // ColorOS, commands 1429 to 1436 of its trace
    for (unsigned fails = 0; fails <= 10u; ++fails) {                        // the command that is not sent; 10 = none
        unsigned n = 0;
        const bool ok = tellStaPowersave(kListenEvery, [&](uint32_t id, uint32_t val) {
            assert(n < 8u && id == kStock[n][0] && val == kStock[n][1]);
            return n++ != fails;
        }, [&] { assert(n == 8u); return n++ != fails; }, [&](uint32_t id, uint32_t val) {
            assert(n == 9u && id == 4u && val == 1u);                        // WMI_VDEV_PARAM_LISTEN_INTERVAL: last, as in wma_set_force_sleep
            return n++ != fails;
        });
        assert(ok == (fails >= 9u) && n == (ok ? 10u : fails + 1u));         // without the last one power save is on all the same
    }
}

static void testAuthTxTracker() {
    AuthTxTracker tx = {};
    tx.begin();
    tx.recordSubmit(0);
    tx.recordSubmit(7);
    tx.recordSubmit(9);
    tx.noteComp(0x8007, 0); // AWDL
    tx.noteComp(8, 3);
    tx.noteComp(7, 1);
    tx.noteComp(9, 2);
    assert(!tx.overAirDone);
    tx.noteComp(0, 3); // late NO_ACK for attempt one
    assert(tx.overAirDone);
    tx.end();
    tx.noteComp(0, 0);
    assert(!tx.overAirDone);

    tx.begin();
    tx.recordSubmit(12);
    tx.recordSubmit(13);
    tx.recordSubmit(14);
    const uint32_t ids[] = {9, 12, 14, 13}, status[] = {0, 2, 0, 1};
    for (unsigned i = 0; i < 4; ++i) {
        tx.noteComp(ids[i], status[i]); // WMI bundle reports
        assert(tx.overAirDone == (i >= 2));
    }
    tx.end();
    assert(!tx.overAirDone);
}

static void testBssChannelGrid() {
    assert(bssFreqToChan(2412) == 1 && bssFreqToChan(2472) == 13 && bssFreqToChan(2484) == 14);
    assert(bssFreqToChan(2413) == 0 && bssFreqToChan(2477) == 0);
    assert(bssFreqToChan(5180) == 36 && bssFreqToChan(5885) == 177 && bssFreqToChan(5221) == 0);
    assert(bssFreqToChan(5210) == 0 && bssFreqToChan(5340) == 0 && bssFreqToChan(5740) == 0);
    const uint8_t ies[] = {0, 1, 'X'};
    const BssObservation rx = {-48, 100, 0x11, 5, ies + 2, 1, ies, sizeof(ies), false};
    const auto center = resolveBssChannelFromIes(ies, sizeof(ies), 5210);
    assert(!center.primaryFreqMhz && !center.primaryChan);
    Opd2515WifiBss ap = {};
    assert(!updateBssObservation(ap, center, rx, 900));
    assert(!ap.freqMhz && !ap.lastSeenMs && !ap.ssidLen && !ap.ieLen);
    assert(updateBssObservation(ap, resolveBssChannelFromIes(ies, sizeof(ies), 5220), rx, 1000));
    assert(!updateBssObservation(ap, center, rx, 1100));
    assert(ap.freqMhz == 5220 && ap.channel == 44 && ap.lastSeenMs == 1000);
    assert(invalidateBssEntry(ap, 5220, 1200));
    assert(!updateBssObservation(ap, center, rx, 1400));
    assert(ap.freqMhz == 5220 && ap.lastSeenMs == 1200 && bssNeedsRevalidation(ap));
    assert(bssFreqToChan(5935) == 2 && bssFreqToChan(5955) == 1 && bssFreqToChan(5975) == 5);
    assert(bssFreqToChan(7115) == 233 && bssFreqToChan(5960) == 0 && bssFreqToChan(7135) == 0);

    const uint8_t ds[] = {3, 1, 6}, ht[] = {61, 1, 60};
    const BssObservation probe = {-40, 100, 0, 0, nullptr, 0, ht, sizeof(ht), true};
    assert(updateBssObservation(ap, resolveBssChannelFromIes(ht, sizeof(ht), 0), probe, 1500));
    assert(ap.freqMhz == 5300 && ap.channel == 60 && !bssNeedsRevalidation(ap));
    ap = {};
    assert(updateBssObservation(ap, resolveBssChannelFromIes(ht, sizeof(ht), 5210), probe, 1600));
    assert(ap.freqMhz == 5300 && ap.channel == 60);
    assert(resolveBssChannelFromIes(ds, sizeof(ds), 0).primaryFreqMhz == 2437);
    assert(resolveBssChannelFromIes(ht, sizeof(ht), 0).primaryFreqMhz == 5300);
    assert(resolveBssChannelFromIes(ht, sizeof(ht), 5935).primaryFreqMhz == 5935);
}

static void testBssPrimaryChannelAndBleed() {
    // 1. Issue #53 exact vector: 5 GHz 80 MHz AP on primary ch 36 (5180 MHz, IE 61 only, no IE 3)
    //    heard while scanning adjacent ch 48 (rxFreqMhz = 5240).
    const uint8_t iesHtOnlyCh36[] = {
        0u, 6u, 'T', 'e', 's', 't', '5', 'G',
        61u, 22u, 36u, 0x05u, 0x04u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };
    const BssChannelInfo c53 = resolveBssChannelFromIes(iesHtOnlyCh36, sizeof(iesHtOnlyCh36), 5240u);
    assert(c53.primaryFreqMhz == 5180u && c53.primaryChan == 36u);
    assert(c53.dsChan == 0u && c53.htPrimaryChan == 36u && c53.fromIe && c53.offChannelBleed);

    // Minimal 1-byte IE 61 (len >= 1) also resolves cleanly
    const uint8_t iesHtMinCh36[] = { 61u, 1u, 36u };
    const BssChannelInfo c53Min = resolveBssChannelFromIes(iesHtMinCh36, sizeof(iesHtMinCh36), 5240u);
    assert(c53Min.primaryFreqMhz == 5180u && c53Min.primaryChan == 36u && c53Min.fromIe && c53Min.offChannelBleed);

    // 2. 5 GHz Beacon with IE 3 (DS Parameter Set = 36) received at rxFreqMhz = 5240 -> 5180 / 36 (NOT 5240!)
    const uint8_t iesDsCh36[] = { 0u, 4u, 'A', 'P', '5', 'G', 3u, 1u, 36u };
    const BssChannelInfo cDs5g = resolveBssChannelFromIes(iesDsCh36, sizeof(iesDsCh36), 5240u);
    assert(cDs5g.primaryFreqMhz == 5180u && cDs5g.primaryChan == 36u);
    assert(cDs5g.dsChan == 36u && cDs5g.fromIe && cDs5g.offChannelBleed);

    // 3. On-channel Beacon (5180, primary=36, rssi=-21) followed by off-channel bleed (5240, primary=36, rssi=-65)
    //    MUST preserve freqMhz=5180, channel=36, on-channel rssi=-21, and existing IE blob!
    const BssChannelInfo cOn = resolveBssChannelFromIes(iesHtOnlyCh36, sizeof(iesHtOnlyCh36), 5180u);
    assert(cOn.primaryFreqMhz == 5180u && cOn.primaryChan == 36u && cOn.fromIe && !cOn.offChannelBleed);

    uint16_t bssFreq = 0u, bssIeLen = 0u;
    uint8_t  bssChan = 0u;
    int16_t  bssRssi = -105;
    uint64_t bssLastSeen = 0u;
    auto applyMockBss = [&](const BssChannelInfo &ch, int16_t rxRssi, uint16_t rxIeLen, uint64_t nowMs) {
        const BssCacheUpdateDecision d = evaluateBssCacheUpdate(bssFreq, bssLastSeen, bssIeLen, ch, nowMs);
        if (d.acceptFreq) {
            bssFreq = ch.primaryFreqMhz;
            if (ch.primaryChan) bssChan = ch.primaryChan;
        }
        if (d.acceptRssi) {
            bssRssi = rxRssi;
            bssLastSeen = nowMs;
        }
        if (d.acceptIe) bssIeLen = rxIeLen;
        return d;
    };

    const BssCacheUpdateDecision d1 = applyMockBss(cOn, -21, 120u, 10000ULL);
    assert(d1.acceptFreq && d1.acceptRssi && d1.acceptIe && !d1.channelChanged && !d1.suppressedBleed);
    assert(bssFreq == 5180u && bssChan == 36u && bssRssi == -21 && bssLastSeen == 10000ULL && bssIeLen == 120u);

    const BssCacheUpdateDecision d2 = applyMockBss(c53, -65, 160u, 10050ULL);
    assert(!d2.acceptFreq && !d2.acceptRssi && !d2.acceptIe && !d2.channelChanged && d2.suppressedBleed);
    assert(bssFreq == 5180u && bssChan == 36u && bssRssi == -21 && bssLastSeen == 10000ULL && bssIeLen == 120u);

    // 3b. Brand-new BSS entry only heard via off-channel bleed still gets created with CORRECTED primaryFreqMhz=5180!
    const BssCacheUpdateDecision dNewBleed = evaluateBssCacheUpdate(0u, 0ULL, 0u, c53, 10050ULL);
    assert(dNewBleed.acceptFreq && dNewBleed.acceptRssi && dNewBleed.acceptIe && !dNewBleed.suppressedBleed);

    // 3c. Stale BSS entry (> 60s old) allows off-channel bleed refresh with corrected primaryFreqMhz=5180
    const BssCacheUpdateDecision dStaleBleed =
        evaluateBssCacheUpdate(5180u, 10000ULL, 120u, c53, 10000ULL + kBssFreshWindowMs + 1ULL);
    assert(dStaleBleed.acceptFreq && dStaleBleed.acceptRssi && dStaleBleed.acceptIe && !dStaleBleed.suppressedBleed);

    // 4. AP channel switch: previously on 5180 (ch 36), now declares IE 61 primary=48 on rxFreqMhz=5240
    const uint8_t iesHtCh48[] = { 61u, 22u, 48u, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0 };
    const BssChannelInfo cSw = resolveBssChannelFromIes(iesHtCh48, sizeof(iesHtCh48), 5240u);
    assert(cSw.primaryFreqMhz == 5240u && cSw.primaryChan == 48u && cSw.fromIe && !cSw.offChannelBleed);
    const BssCacheUpdateDecision dSw = applyMockBss(cSw, -26, 96u, 15000ULL);
    assert(dSw.acceptFreq && dSw.acceptRssi && dSw.acceptIe && dSw.channelChanged && !dSw.suppressedBleed);
    assert(bssFreq == 5240u && bssChan == 48u && bssRssi == -26 && bssLastSeen == 15000ULL && bssIeLen == 96u);

    // 4b. AP channel switch heard via off-channel bleed (was 5240/48, now declares IE 61 primary=36 heard on 5220)
    const BssChannelInfo cSwBleed = resolveBssChannelFromIes(iesHtOnlyCh36, sizeof(iesHtOnlyCh36), 5220u);
    assert(cSwBleed.primaryFreqMhz == 5180u && cSwBleed.primaryChan == 36u && cSwBleed.offChannelBleed);
    const BssCacheUpdateDecision dSwBleed = applyMockBss(cSwBleed, -58, 110u, 16000ULL);
    assert(dSwBleed.acceptFreq && dSwBleed.acceptRssi && dSwBleed.acceptIe && dSwBleed.channelChanged && !dSwBleed.suppressedBleed);
    assert(bssFreq == 5180u && bssChan == 36u && bssRssi == -58);

    // 5. 2.4 GHz bleed: AP on ch 6 (2437 MHz, IE 3 = 6) heard on ch 7 (2442 MHz) -> resolves 2437 / 6
    const uint8_t ies2gCh6[] = { 3u, 1u, 6u };
    const BssChannelInfo c2g = resolveBssChannelFromIes(ies2gCh6, sizeof(ies2gCh6), 2442u);
    assert(c2g.primaryFreqMhz == 2437u && c2g.primaryChan == 6u && c2g.fromIe && c2g.offChannelBleed);

    // 2.4 GHz ch 14 (2484 MHz) heard on ch 13 (2472 MHz)
    const uint8_t ies2gCh14[] = { 3u, 1u, 14u };
    const BssChannelInfo c2g14 = resolveBssChannelFromIes(ies2gCh14, sizeof(ies2gCh14), 2472u);
    assert(c2g14.primaryFreqMhz == 2484u && c2g14.primaryChan == 14u && c2g14.fromIe && c2g14.offChannelBleed);

    // Dual IE preference: valid IE 3 takes precedence over IE 61 on 2.4 GHz
    const uint8_t iesDual2g[] = { 3u, 1u, 6u, 61u, 1u, 11u };
    const BssChannelInfo cDual2g = resolveBssChannelFromIes(iesDual2g, sizeof(iesDual2g), 2442u);
    assert(cDual2g.primaryFreqMhz == 2437u && cDual2g.primaryChan == 6u && cDual2g.fromIe && cDual2g.offChannelBleed);

    // 6. Bogus / corrupt / cross-band / truncated IE channels safely fall back to rxFreqMhz
    const uint8_t iesBogus0[] = { 3u, 1u, 0u };
    const BssChannelInfo cB0 = resolveBssChannelFromIes(iesBogus0, sizeof(iesBogus0), 5240u);
    assert(cB0.primaryFreqMhz == 5240u && cB0.primaryChan == 48u && !cB0.fromIe && !cB0.offChannelBleed);

    const uint8_t iesBogus255[] = { 61u, 1u, 255u };
    const BssChannelInfo cB255 = resolveBssChannelFromIes(iesBogus255, sizeof(iesBogus255), 5240u);
    assert(cB255.primaryFreqMhz == 5240u && cB255.primaryChan == 48u && !cB255.fromIe && !cB255.offChannelBleed);

    // Cross-band: 2.4 GHz ch 6 inside a 5 GHz RX frame must be ignored
    const BssChannelInfo cCross5g = resolveBssChannelFromIes(ies2gCh6, sizeof(ies2gCh6), 5240u);
    assert(cCross5g.primaryFreqMhz == 5240u && cCross5g.primaryChan == 48u && !cCross5g.fromIe && !cCross5g.offChannelBleed);

    // Cross-band: 5 GHz ch 36 inside a 2.4 GHz RX frame must be ignored
    const BssChannelInfo cCross2g = resolveBssChannelFromIes(iesHtMinCh36, sizeof(iesHtMinCh36), 2437u);
    assert(cCross2g.primaryFreqMhz == 2437u && cCross2g.primaryChan == 6u && !cCross2g.fromIe && !cCross2g.offChannelBleed);

    // Bogus IE 3 (2.4 GHz ch 6) + valid IE 61 (5 GHz ch 36) on 5240 -> falls through to valid IE 61!
    const uint8_t iesBogusDsValidHt[] = { 3u, 1u, 6u, 61u, 1u, 36u };
    const BssChannelInfo cFallHt = resolveBssChannelFromIes(iesBogusDsValidHt, sizeof(iesBogusDsValidHt), 5240u);
    assert(cFallHt.primaryFreqMhz == 5180u && cFallHt.primaryChan == 36u && cFallHt.fromIe && cFallHt.offChannelBleed);

    // Non-primary 5 GHz channels (e.g. VHT80 center ch 42, radar gap ch 70, invalid ch 150) rejected
    for (uint8_t bad5g : { uint8_t(38u), uint8_t(42u), uint8_t(70u), uint8_t(150u), uint8_t(155u) }) {
        const uint8_t iesBad5g[] = { 61u, 1u, bad5g };
        const BssChannelInfo cBad = resolveBssChannelFromIes(iesBad5g, sizeof(iesBad5g), 5745u);
        assert(cBad.primaryFreqMhz == 5745u && cBad.primaryChan == 149u && !cBad.fromIe && !cBad.offChannelBleed);
    }

    // Valid 5 GHz primary channel boundaries across UNII-1/2A/2C/3/4
    assert(isValid5gPrimaryChan(36u) && isValid5gPrimaryChan(64u));
    assert(isValid5gPrimaryChan(100u) && isValid5gPrimaryChan(144u));
    assert(isValid5gPrimaryChan(149u) && isValid5gPrimaryChan(165u) && isValid5gPrimaryChan(177u));

    // Truncated / empty / null IEs safely fall back without OOB read
    const uint8_t iesTrunc[] = { 61u, 22u, 36u };
    const BssChannelInfo cTr = resolveBssChannelFromIes(iesTrunc, sizeof(iesTrunc), 5240u);
    assert(cTr.primaryFreqMhz == 5240u && cTr.primaryChan == 48u && !cTr.fromIe && !cTr.offChannelBleed);
    const BssChannelInfo cNull = resolveBssChannelFromIes(nullptr, 0u, 5240u);
    assert(cNull.primaryFreqMhz == 5240u && cNull.primaryChan == 48u && !cNull.fromIe && !cNull.offChannelBleed);

    // 7. 6 GHz RX frames (5955..7115 MHz) preserve rxFreqMhz cleanly even if IE 3/61 appears
    const BssChannelInfo c6g1 = resolveBssChannelFromIes(iesHtMinCh36, sizeof(iesHtMinCh36), 5955u);
    assert(c6g1.primaryFreqMhz == 5955u && c6g1.primaryChan == 1u && !c6g1.fromIe && !c6g1.offChannelBleed);
    const BssChannelInfo c6g37 = resolveBssChannelFromIes(iesDsCh36, sizeof(iesDsCh36), 6135u);
    assert(c6g37.primaryFreqMhz == 6135u && c6g37.primaryChan == 37u && !c6g37.fromIe && !c6g37.offChannelBleed);
    const BssChannelInfo c6g233 = resolveBssChannelFromIes(nullptr, 0u, 7115u);
    assert(c6g233.primaryFreqMhz == 7115u && c6g233.primaryChan == 233u && !c6g233.fromIe && !c6g233.offChannelBleed);
}

static void testAwdlQuiesceDuringRestart() {
    // Keep the two upstream #251 orderings, with the same target as the Wi-Fi worker.
    opd2515_awdl::AwdlTarget s{};
    auto quiesce = [&](bool up) {
        return opdAwdlQuiesce(up, [&](int enable, uint32_t mode) { s.request(enable && mode); });
    };
    auto resume = [&]() {
        if (opdWifiResumeAwdl(s.pending, s.want)) s.invalidate();
    };
    auto start = [&]() {
        s.request(true);
        s.pending = false;
        s.complete(s.generation, true);
        assert(s.ticket());
    };
    start();
    resume();
    assert(s.pending && s.want && !s.ticket());
    assert(!quiesce(false) && s.pending && !s.want);
    start();
    assert(quiesce(true));
    resume();
    assert(s.pending && !s.want && !s.ticket());
    assert(s.stopping());
    s.pending = false; // worker claimed and completed OFF
    assert(!s.stopping());
    s.defer(s.generation); // unposted or incomplete
    assert(s.stopping());
    s.request(true);
    assert(!s.stopping()); // later ON supersedes the wait
}

static void testWifiRecovery() {
    using Recovery = OpdWifiRecovery;
    bool suppressed = true;
    assert(opdWifiResumeAwdl(false, true)); // including failure while START was in flight
    assert(!opdWifiResumeAwdl(false, false));
    assert(opdWifiResumeAwdl(true, true));
    assert(opdWifiResumeAwdl(true, false)); // pending stop remains queued

    {
        Recovery m;
        const auto epoch = m.begin(), intent = m.intent;
        assert(m.associateError(true) == ENETDOWN);
        assert(m.intent == intent && !m.cancelled);
        const bool announce = m.finish(epoch, true, true, suppressed);
        int available = 0, changed = 0;
        opdWifiNotify(announce, true, [&](bool up) { available += up ? 1 : -1; }, [&] { ++changed; });
        assert(available == 1 && changed == 1 && !suppressed && m.allowOpen(true));
        assert(!m.powerOn(true, false)); // a subsequent real OFF must not be masked
        assert(m.associateError(true) == 0 && m.selectNetwork() != intent && !m.cancelled);
        m.disconnect();
        m.setPower(true); // already logically on
        assert(!m.cancelled && m.allowOpen(true));
    }
    {
        Recovery m;
        unsigned calls = 0;
        auto epoch = m.begin();
        suppressed = true;
        bool ok = opdWifiRetry([&](unsigned) { ++calls; return false; });
        assert(calls == 2 && !m.finish(epoch, ok, true, suppressed) && m.offline());
        assert(m.associateError(true) == ENETDOWN && !m.powerOn(true, true));
        m.setPower(true);
        assert(m.retryPending() && !m.offline() && !m.acceptsRequests(true));
        assert(!m.finish(epoch, true, true, suppressed) && suppressed);
        m.setPower(false);
        assert(m.offline() && !m.retryPending());
        m.setPower(true);
        auto retry = m.begin();
        assert(retry != epoch && !m.retryPending() && !m.acceptsRequests(true));
        assert(m.finish(retry, true, true, suppressed) && !suppressed);
        assert(m.powerOn(true, true) && m.associateError(true) == 0);
    }
    for (bool power : {false, true}) {
        Recovery m{};
        auto epoch = m.begin();
        assert(m.powerOn(power, false) == power); // R05, raw OFF
        assert(!m.allowOpen(power)); // R06
        assert(!m.acceptsRequests(power) && !m.dataReady(m.transient(), true, false));
        assert(!m.finish(epoch - 1, true, power, suppressed));
        assert(m.transient());
        assert(m.finish(epoch, true, power, suppressed) == power);
        assert(!m.finish(epoch, true, power, suppressed));
        assert(m.acceptsRequests(power) == power && !m.dataReady(false, true, true));
        assert(!m.dataReady(false, false, false) && m.dataReady(false, true, false));
        assert(m.allowOpen(power) == power);
        const auto newer = m.begin();
        assert(!m.finish(epoch, true, power, suppressed) && m.transient());
        assert(!m.finish(newer, false, power, suppressed) && !m.powerOn(power, true));
        assert(!m.acceptsRequests(power) && !m.allowOpen(power) && !m.finish(newer, true, power, suppressed));
    }
    for (unsigned action = 0; action < 2; ++action) {
        Recovery m{};
        auto epoch = m.begin();
        if (action == 0) m.setPower(false);
        if (action == 1) m.disconnect();
        const bool power = action != 0;
        assert(m.powerOn(power, false) == power);
        assert(!m.finish(epoch, true, power, suppressed) && m.cancelled);
        assert(!m.allowOpen(power));
        m.setPower(true);
        assert(!m.cancelled && m.acceptsRequests(true));
    }
    for (unsigned success = 1; success <= 3; ++success) {
        Recovery m{};
        const auto epoch = m.begin();
        unsigned calls = 0;
        const bool ok = opdWifiRetry([&](unsigned index) {
            assert(index == calls && m.transient());
            return ++calls == success;
        });
        assert(calls == (success == 1 ? 1u : 2u));
        assert(m.finish(epoch, ok, true, suppressed) == (success <= 2));
        assert(!m.powerOn(true, false) && m.powerOn(true, true) == (success <= 2));
        std::vector<int> events;
        opdWifiNotify(ok, ok, [&](bool up) { events.push_back(up ? 55 : -55); },
                      [&]() { events.push_back(1); });
        opdWifiNotify(false, true, [&](bool) { assert(false); }, []() { assert(false); });
        assert(events.size() == 2 && events[0] == (ok ? 55 : -55) && events[1] == 1);
    }
    for (unsigned bits = 0; bits < 128; ++bits) {
        assert(opdWifiReady(bits & 1, bits & 2, bits & 4, bits & 8, bits & 16,
                            bits & 32, bits & 64) == (bits == 31));
    }
    Recovery m{};
    auto old = m.scheduleCached();
    auto epoch = m.begin();
    assert(!m.completeCached(old));
    assert(m.finish(epoch, true, true, suppressed));
    auto fresh = m.scheduleCached();
    assert(!m.completeCached(old) && m.completeCached(fresh) && !m.completeCached(fresh));
    auto aborted = m.scheduleCached();
    m.invalidateCached();
    assert(!m.completeCached(aborted));
    auto intent = m.selectNetwork();
    m.disconnect();
    assert(intent != m.intent && m.cancelled);
}

// What airportd is told of a restart, whatever it or the user does meanwhile, in any order. Wi-Fi may be off when it begins.
static void testRestartIsTold() {
    enum Act { None, PowerOff, PowerOn, Leave, Acts };   // Leave: `s6 wifi leave`, the system sleep, or airportd lets go of the network
    for (unsigned code = 0; code < 8u * Acts * Acts * Acts; ++code) {
        const bool tell = code & 1u, ready = code & 2u, startOn = code & 4u;
        unsigned rest = code / 8u;
        OpdWifiRecovery m;
        m.tell = tell;
        bool power = startOn, suppressed = true, closed = !startOn;   // closed: the last word was "off" or "leave"
        if (!startOn) m.setPower(false);
        std::vector<bool> heard;
        const auto say = [&](bool available) { m.gone = !available; heard.push_back(available); };
        const auto epoch = m.begin();
        if (m.sayGone(power, true, false)) say(false);
        const bool told = tell && startOn;
        assert(heard == std::vector<bool>(told ? 1u : 0u, false));
        for (unsigned k = 0; k < 3u; ++k, rest /= Acts) {
            switch (rest % Acts) {
            case PowerOff: power = false; m.setPower(false); closed = true; break;
            case PowerOn:  power = true; m.setPower(true); closed = false; break;
            case Leave:    m.disconnect(); closed = true; break;
            default: break;
            }
        }
        opdWifiNotify(m.finish(epoch, ready, power, suppressed), ready, say, [] {});
        assert(m.acceptsRequests(true) == ready);
        if (!ready) assert(heard.size() == (told ? 2u : 1u) && !heard.back() && m.gone);
        // "Gone" is always taken back once the driver runs. If it was not said, everything is as without it.
        if (ready && told) assert(heard == std::vector<bool>({false, true}) && !m.gone);
        if (ready && !told) assert(heard == std::vector<bool>(closed ? 0u : 1u, true));
        // The news does not open a network that was switched off or left
        if (ready) assert(suppressed == closed && m.cancelled == closed);
    }
    // airportd hears of the beginning only if it can use it: every combination of the driver's state
    for (unsigned bits = 0; bits < 64u; ++bits) {
        OpdWifiRecovery m;
        m.tell = bits & 1u;
        m.cancelled = !(bits & 2u);   // the network was left before the restart
        m.gone = !(bits & 4u);        // it has heard so already
        assert(m.sayGone(bits & 8u, bits & 16u, !(bits & 32u)) == (bits == 63u));
    }
    assert(OpdWifiRecovery().tell);   // on by default
    bool suppressed = true;
    OpdWifiRecovery m;            // the restart failed; Wi-Fi is switched on again, and off before the next restart is over
    m.gone = true;
    assert(!m.finish(m.begin(), false, true, suppressed));
    m.setPower(true);
    const auto epoch = m.begin();
    m.setPower(false);
    assert(m.finish(epoch, true, false, suppressed) && suppressed);
}

static void testBootAndRestartTickets() {
    using State = OpdWpssState;
    OpdWpssTickets q;
    auto poll = [&](uint32_t ticket, bool up, bool fatal) {
        return q.state(ticket, q.completed(), up, up ? 13 : 0, up ? 9 : 0, fatal);
    };
    // A kCmdWpss queued behind a previous crash must not fail on poll 0.
    const auto boot = q.issue();
    assert(poll(boot, false, true) == State::Waiting);
    q.complete(true);
    assert(poll(boot, true, false) == State::Ready);
    const auto restart = q.issue();
    assert(poll(restart, true, false) == State::Waiting);
    q.complete(false); // runWpssBringup failed without setting kSmp2pFatal
    assert(poll(restart, false, false) == State::Failed);
    assert(poll(restart, true, false) == State::Failed);
    const auto first = q.issue();
    const auto second = q.issue();
    q.complete(false);
    assert(poll(first, false, false) == State::Failed);
    assert(poll(second, false, true) == State::Waiting);
    q.complete(true);
    assert(poll(second, true, false) == State::Ready);
}

static void testWpssRestart() {
    // R07. A previously healthy endpoint never proves completion of our ticket.
    using State = OpdWpssState;
    assert(opdWpssState(34, 34, 33, true, 13, 9, false, true) == State::Waiting);
    assert(opdWpssState(34, 34, 33, true, 13, 9, true, true) == State::Waiting); // old crash
    assert(opdWpssState(34, 35, 34, true, 13, 9, false, true) == State::Failed);
    assert(opdWpssState(34, 34, 34, true, 13, 9, true, true) == State::Failed);
    assert(opdWpssState(34, 34, 34, false, 13, 9, false, true) == State::Waiting);
    assert(opdWpssState(34, 34, 34, true, 13, 0, false, true) == State::Waiting);
    assert(opdWpssState(34, 34, 34, true, 0, 9, false, true) == State::Waiting);
    assert(opdWpssState(34, 34, 34, true, 13, 9, false, true) == State::Ready);
    assert(opdWpssState(0, 0, UINT32_MAX, true, 13, 9, false, true) == State::Waiting);
    assert(opdWpssState(0, 0, 0, true, 13, 9, false, true) == State::Ready);

    const OpdWlfwEndpoint ep{34, 13, 9};
    assert(ep.matches(34, 13, 9));
    assert(!ep.matches(33, 13, 9) && !ep.matches(34, 99, 9) && !ep.matches(34, 13, 10));
    assert(opdWlfwReply(2, 32, 10, 32, 10));
    assert(!opdWlfwReply(4, 32, 10, 32, 10));
    assert(!opdWlfwReply(2, 33, 10, 32, 10));
    assert(!opdWlfwReply(2, 32, 11, 32, 10));
    for (int scenario = 0; scenario < 5; ++scenario) {
        unsigned ticks = 0;
        bool healthy = true;
        auto result = opdWlfwWait([&]() { return healthy; },
                                  [&]() { return ticks >= 350; }, [&]() {
            ++ticks;
            if (scenario == 0 || scenario == 1) healthy = false;
            if (scenario == 2) healthy = ep.matches(35, 13, 9);
            return scenario == 1 || scenario == 3; // fatal racing a matching response
        });
        if (scenario < 3) assert(result == OpdWlfwResult::Aborted && ticks == 1);
        if (scenario == 3) assert(result == OpdWlfwResult::Done && ticks == 1);
        if (scenario == 4) assert(result == OpdWlfwResult::Timeout && ticks == 350); // busy queue
    }
}

static void testHotspotScanCacheAndQueue() {
    static_assert(kBssCacheMax == 256u, "dense-area BSS cache capacity");
    constexpr uint64_t now = 500000;

    // 1. All-zero hidden SSID beacons must be treated as empty so they never overwrite ProbeResp SSIDs
    const uint8_t zeroSsid[6] = {0, 0, 0, 0, 0, 0};
    const uint8_t realSsid[6] = {'i', 'P', 'h', 'o', 'n', 'e'};
    const uint8_t embNul[3]   = {'a', 0, 'p'};
    assert(isAllZeroSsid(zeroSsid, sizeof(zeroSsid)));
    assert(!isAllZeroSsid(realSsid, sizeof(realSsid)));
    assert(!isAllZeroSsid(embNul, sizeof(embNul)));
    assert(!isAllZeroSsid(nullptr, 0));

    // 2. Eviction policy: stale entries evicted first; among fresh entries, weakest RSSI evicted
    //    before strong nearby hotspot (-20 dBm), and pinned BSSID is never evicted.
    Opd2515WifiBss aps[4] = {};
    for (int i = 0; i < 4; ++i) {
        aps[i].bssid[0] = 0x02;
        aps[i].bssid[5] = static_cast<uint8_t>(i + 1);
        aps[i].lastSeenMs = now - 1000;
        aps[i].rssiDbm = -50;
    }
    aps[0].rssiDbm = -20; aps[0].lastSeenMs = now - 3000; // strong hotspot seen 3s ago
    aps[1].rssiDbm = -91; aps[1].lastSeenMs = now - 500;  // weak office AP seen 0.5s ago
    aps[2].rssiDbm = -40; aps[2].lastSeenMs = now - 70000; // stale entry (>60s)
    aps[3].rssiDbm = -95; aps[3].lastSeenMs = now - 200;  // pinned AP

    // Stale slot 2 must be evicted before any fresh slot
    assert(selectBssEvictionSlot(aps, 4, aps[3].bssid, now) == 2u);
    // Make slot 2 fresh; now weakest non-pinned fresh slot 1 (-91 dBm) must be evicted, not slot 0 (-20 dBm) or pinned slot 3 (-95 dBm)
    aps[2].lastSeenMs = now - 400;
    assert(selectBssEvictionSlot(aps, 4, aps[3].bssid, now) == 1u);
}

// The firmware's own suspend before a system sleep. Expected bytes from the Linux ath12k driver (wmi.h): WMI_GRP_SUSPEND 0x11 gives the command
// ids 0x11001/0x11002, WMI_TAG_PDEV_SUSPEND_CMD = 115, WMI_TAG_PDEV_RESUME_CMD = 116, TLV header = tag << 16 | length without the header; the
// HTC answers 6 and 7 from htc.h (ATH12K_HTC_MSG_SEND_SUSPEND_COMPLETE, _NACK_SUSPEND).
void testWifiSuspendCommands() {
    uint8_t s[0x0c], r[0x08];
    memset(s, 0xff, sizeof(s));
    memset(r, 0xff, sizeof(r));
    static const uint8_t wantS[0x0c] = {0x08, 0x00, 0x73, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t wantR[0x08] = {0x04, 0x00, 0x74, 0x00, 0x01, 0x00, 0x00, 0x00};
    assert(buildWmiPdevSuspendCmd(s, 1u) == sizeof(wantS) && memcmp(s, wantS, sizeof(wantS)) == 0);
    assert(buildWmiPdevResumeCmd(r, 1u) == sizeof(wantR) && memcmp(r, wantR, sizeof(wantR)) == 0);
    assert(kWmiCmdPdevSuspend == 0x11001u && kWmiCmdPdevResume == 0x11002u);
    assert(kHtcMsgSuspendDone == 6u && kHtcMsgSuspendRefused == 7u);
}

// The line `s6 wifi join <network> <passphrase>` reaches the log without the two. Every other line is logged whole, scripts look for them.
static void testConsoleLineInLog() {
    const char *shown = opd2515_wmi::loggedConsoleLine("join Lab secret-12");
    assert(std::strstr(shown, "Lab") == nullptr && std::strstr(shown, "secret") == nullptr && std::strncmp(shown, "join", 4) == 0);
    for (const char *other : { "stats", "temp", "status", "leave", "joined", "scan 5180", "ps on" }) assert(std::strcmp(opd2515_wmi::loggedConsoleLine(other), other) == 0);
}

// Ethernet A is still queued when the peer appears, vanishes or changes
// channel schedule. B for the same address must not pass A on another path.
static void testAwdlPendingData() {
    assert(awdlQueuedDataUsesTcl(0u, true, true, false, true));
    assert(awdlQueuedDataUsesTcl(0u, false, true, true, true));
    assert(!awdlQueuedDataUsesTcl(0u, true, false, false, true)); // not configured
    assert(!awdlQueuedDataUsesTcl(0u, true, true, true, true));   // sparse, cross-channel
    assert(!awdlQueuedDataUsesTcl(0u, true, true, false, false)); // listening elsewhere
    assert(!awdlQueuedDataUsesTcl(1u, true, true, false, true));  // forced WMI
    assert(!awdlQueuedDataUsesTcl(2u, true, false, false, true)); // forced TCL still needs a peer
    using Path = AwdlDataPath;
    using namespace opd2515_awdl;
    struct Frame { uint16_t len; uint8_t frame[64]; };
    struct Queues {
        uint32_t awdlDataTxMode = 0;
        AwdlWakeQueueMeta awdlWakeMeta;
        AwdlTxQueue<2> awdlOffTx, awdlDefer;
        Frame pendAwdlOffTx[2] = {}, awdlDeferQ[2] = {};
    } q;
    AwdlTxCounters tally;
    const uint8_t peer[] = {2, 3, 4, 5, 6, 7}, other[] = {2, 3, 4, 5, 6, 8};
    auto enqueue = [&](auto &fifo, Frame *buf, const uint8_t *dst) {
        const auto i = fifo.push();
        assert(i >= 0);
        buf[i].len = kAwdlRawDataHdrLen;
        memcpy(buf[i].frame + 4, dst, 6); // IEEE 802.11 QoS Addr1
    };
    enqueue(q.awdlOffTx, q.pendAwdlOffTx, peer);
    assert(!q.awdlOffTx.finish(0, AwdlPost::Busy, tally));
    assert(awdlDataPath(q, peer, false, true, false) == Path::Offchan);
    assert(awdlDataPath(q, peer, true, true, true) == Path::Offchan);
    assert(awdlDataPath(q, peer, false, true, true, true) == Path::Offchan);
    assert(awdlDataPath(q, other, true, true, false) == Path::Tcl);
    assert(q.awdlOffTx.finish(0, AwdlPost::Sent, tally));
    assert(awdlDataPath(q, peer, false, true, false) == Path::Tcl);
    enqueue(q.awdlOffTx, q.pendAwdlOffTx, other);
    enqueue(q.awdlOffTx, q.pendAwdlOffTx, peer); // wrapped tail
    assert(awdlDataPath(q, peer, true, true, false) == Path::Offchan);
    q.awdlOffTx.reset(tally);
    assert(q.awdlWakeMeta.pushSlot(peer, 90) == 0);
    assert(awdlDataPath(q, peer, true, false, false) == Path::Wake);
    q.awdlWakeMeta.resetAll(&tally);
    assert(awdlDataPath(q, peer, true, true, true) == Path::Wake);
    assert(awdlDataPath(q, peer, false, true, true, true) == Path::Wake);
    assert(awdlDataPath(q, peer, false, true, true, false) == Path::Tcl);
    assert(awdlDataPath(q, peer, false, true, false, true) == Path::Tcl);
    assert(awdlDataPath(q, peer, false, false, true, true) == Path::Offchan);
    enqueue(q.awdlDefer, q.awdlDeferQ, peer);
    assert(awdlDataPath(q, peer, false, true, true, true) == Path::Defer);
    assert(awdlDataPath(q, other, false, true, true, true) == Path::Defer);
    assert(awdlDataPath(q, peer, true, true, true) == Path::Defer);
    assert(awdlDataPath(q, peer, true, false, false) == Path::Defer);
    assert(awdlDataPath(q, other, true, false, false) == Path::Offchan);
    q.awdlDefer.reset(tally);
    q.awdlDataTxMode = 2;
    assert(awdlDataPath(q, peer, true, false, false) == Path::Defer);
    assert(awdlDataPath(q, peer, true, true, true) == Path::Tcl);
    assert(awdlDataPath(q, kAwdlBcast, false, false, false) == Path::Tcl);
    assert(awdlDataPath(q, peer, false, true, true, true) == Path::Tcl);
    q.awdlDataTxMode = 1;
    assert(awdlDataPath(q, peer, false, true, true, true) == Path::Offchan);

    uint64_t first = 0;
    awdlPostTimed(4500, first, [] { return false; });
    assert(!first);
    awdlPostTimed(4503, first, [] { return true; });
    assert(first == 4503);
}

static void testAwdlIdlePause() {
    using R = opd_awdl_watch::Receipt;
    constexpr uint64_t ms = 1000000;
    R r{};
    assert(!r.live() && !r.resume(0) && !r.pause(0, 0, 5180));
    const auto begin = [&] {
        r = {};
        assert(r.pause(100 * ms, 42, 5180));
        assert(r.run == 42 && r.view.state == R::Pending);
        assert(!r.pause(110 * ms, 99, 5220));
        assert(r.beginStop(120 * ms, true));
    };
    const auto park = [&] {
        begin();
        r.stopped(true, 200 * ms);
        assert(r.paused() && r.view.stoppedAt == 200 * ms);
    };
    const auto wake = [&](uint64_t at) {
        assert(r.beginWake(at) && !r.beginWake(at + ms));
        r.view.startAt = at;
        r.view.upAt = at + 64 * ms;
        r.finished(true, r.view.upAt);
        assert(!r.live() && r.view.state == R::Done);
    };
    const auto airdrop = [&](uint64_t at) { r.systemRequest(R::Airdrop, 120, at); };

    // _airdrop._tcp during Pending, Stopping, Paused, Waking and exact deadline races.
    assert(r.pause(100 * ms, 42, 5180));
    airdrop(101 * ms);
    assert(r.view.state == R::Cancelled && r.view.reason == R::Activity && !r.beginStop(102 * ms, true));
    for (bool stopping : {false, true}) {
        begin();
        if (stopping) airdrop(150 * ms);
        r.stopped(true, 200 * ms);
        if (!stopping) airdrop(210 * ms);
        const auto first = (stopping ? 150 : 210) * ms;
        r.systemRequest(R::Asquic, 120, 211 * ms);
        assert(!strcmp(r.requestText(), "airdrop+") && r.view.nativeAt == first && r.view.native == 120);
        assert(r.view.reason == R::Activity && r.wakeAt == first && r.beginWake(212 * ms));
        airdrop(213 * ms);
        assert(!r.beginWake(214 * ms) && r.wakeAt == first && r.view.nativeAt == first);
    }
    const auto deadline = 200 * ms + R::Window;
    park(); r.systemRequest(R::Resolve, 120, deadline); airdrop(deadline);
    assert(r.beginWake(deadline) && r.view.reason == R::Activity && r.first == R::Resolve);
    park(); airdrop(deadline);
    assert(r.beginWake(deadline) && r.view.reason == R::Activity && r.first == R::Airdrop);
    park();
    assert(r.beginWake(deadline));
    airdrop(deadline);
    assert(r.view.reason == R::Timeout && !r.first && !r.view.nativeAt);

    // The 25 second limit starts at confirmed STOP.
    park();
    assert(!r.wakeBeforeScan());
    assert(!r.pause(25000 * ms, 42, 5180) && !r.beginWake(25199 * ms));
    wake(25200 * ms);
    assert(r.view.reason == R::Timeout && !r.view.nativeAt);
    r.expire(55000 * ms);
    assert(!r.live() && !r.pause(55263 * ms, 42, 5180));
    assert(r.pause(55264 * ms, 42, 5180) && !r.view.nativeAt && !r.view.stoppedAt);
    assert(r.resume(55265 * ms) && !r.live() && !r.beginStop(55266 * ms, true));

    // Section 8: traffic registration preceded asquic by 9878 ms.
    park();
    r.systemRequest(R::Traffic, 164, 1000 * ms);
    assert(r.view.reason == R::Activity && r.wakeAt == 1000 * ms);
    r.systemRequest(R::Asquic, 120, 1001 * ms);
    wake(1002 * ms);
    r.systemRequest(R::Asquic, 120, 10878 * ms);
    assert(r.first == R::Traffic && r.view.native == 164 && r.view.nativeAt == 1000 * ms);
    assert(r.view.upAt - r.view.startAt == 64 * ms);
    for (auto request : {R::Asquic, R::Airdrop, R::Browse, R::Resolve, R::Sync}) {
        park();
        r.systemRequest(request, request == R::Sync ? 117 : 120, 300 * ms);
        r.input(R::Action, 301 * ms);
        assert(r.first == request && r.view.nativeAt == 300 * ms);
        wake(301 * ms);
    }
    park(); assert(r.resume(400 * ms)); wake(400 * ms);
    assert(!r.view.nativeAt && !r.resume(500 * ms));
    park(); r.input(R::Data, 250 * ms);
    assert(!r.view.nativeAt && r.view.dataAt == 250 * ms);
    wake(250 * ms);
    begin();
    r.systemRequest(R::Traffic, 164, 150 * ms); // overlaps STOP
    r.stopped(true, 200 * ms);
    assert(r.beginWake(200 * ms));
    r.view.startAt = 200 * ms;
    r.finished(false, 600 * ms, true);
    assert(r.waitingReply && r.failedAt - r.view.startAt == 400 * ms);
    assert(!r.live() && r.view.state == R::Failed && r.view.reason == R::Start && !r.view.upAt);
    begin(); r.stopped(false, 130 * ms);
    assert(!r.live() && r.view.reason == R::Stop);
    park();
    r.systemRequest(R::Asquic, 120, 250 * ms);
    assert(!r.wakeBlocked(1749 * ms) && r.wakeBlocked(1750 * ms));
    assert(r.view.reason == R::Blocked && !r.live() && !r.view.upAt && !r.beginWake(1800 * ms));
    assert(!r.waitingReply && r.failedAt == 1750 * ms);
    // Scan / key exchange in flight must not consume START's Fresh budget.
    park();
    r.systemRequest(R::Asquic, 120, 250 * ms);
    assert(r.wakeBeforeScan());
    r.expire(2250 * ms, true);
    assert(!r.wakeBlocked(2251 * ms) && r.wakeAt == 250 * ms);
    auto stuck = r;
    assert(!stuck.wakeBlocked(3749 * ms) && stuck.wakeBlocked(3750 * ms));
    wake(2300 * ms);
    auto &sta = wifi_queue_test::gWifi;
    const auto savedState = sta.staState;
    const bool savedScan = sta.scanActive;
    sta.scanActive = false;
    park();
    r.systemRequest(R::Traffic, 164, 250 * ms);
    sta.staState = OPD_STA_KEYS;
    r.expire(2250 * ms, wifi_queue_test::wifiAwdlStaBusy());
    assert(!r.wakeBlocked(2250 * ms) && r.wakeAt == 250 * ms);
    sta.staState = OPD_STA_UP;
    r.expire(2251 * ms, wifi_queue_test::wifiAwdlStaBusy());
    stuck = r;
    assert(!stuck.wakeBlocked(3749 * ms) && stuck.wakeBlocked(3750 * ms));
    wake(2251 * ms);
    sta.staState = savedState;
    sta.scanActive = savedScan;
    park(); assert(!r.wakeBlocked(300 * ms) && r.view.reason == R::Unsafe); wake(400 * ms);
    park(); r.cancel(R::Reset); assert(!r.beginWake(300 * ms) && !r.live());
    park(); assert(!r.beginWake(270 * ms));
    r.input(R::Action, 280 * ms);
    assert(r.view.actionAt == 280 * ms && !r.view.nativeAt);
    wake(281 * ms);
    r = {};
    assert(r.pause(0, 42, 5180));
    r.systemRequest(R::Traffic, 164, ms);
    assert(!r.beginStop(2 * ms, true) && !r.live());
    assert(r.pause(3 * ms, 42, 5180) && !r.beginStop(1503 * ms, true) && !r.live());
    std::puts("PASS: AWDL idle pause, AirDrop races, 25s timeout, auto off, errors and 30s hold");
}

static void testAwdlParkedTicket() {
    // A temporary radio stop leaves the original system link installed.
    // The producer can retain a frame, never ring a hardware doorbell.
    opd2515_awdl::AwdlTarget target{};
    target.request(true);
    const auto run = target.generation;
    target.pending = false;
    target.complete(run, true);
    assert(target.queueTicket(0, 0) == run);
    target.ready = 0;
    assert(!target.queueTicket(run, run));  // ordinary teardown
    target.rotating = true;
    assert(target.queueTicket(run, run) == run && !target.ticket() && !target.canPost(run, nullptr));
    assert(!target.queueTicket(0, run) && !target.queueTicket(run, 0));
    assert(!target.queueTicket(run + 1, run + 1) && !target.queueTicket(run, run + 1));
    target.changing = true;
    assert(!target.queueTicket(run, run));
    target.changing = false;
    target.pending = true;
    assert(!target.queueTicket(run, run));
    target.pending = false;
    target.failed = true;
    assert(!target.queueTicket(run, run));
    target.failed = false;
    target.request(false);
    assert(!target.queueTicket(run, run) && !target.ticket());
}

int main() {
    testAwdlIdlePause();
    testAwdlParkedTicket();
    testAwdlPendingData();
    testWifiSuspendCommands();
    wifi_queue_test::testWmiFrameRecovery();
    wifi_queue_test::testMgmtRxSubmission();
    wifi_queue_test::testWorkerGates();
    wifi_queue_test::testRekeyOrder();
    wifi_queue_test::testEapolTimeout();
    wifi_queue_test::testJoinDeadline();
    wifi_queue_test::testApTransport();
    wifi_queue_test::testAwdlJoinWaits();
    wifi_queue_test::testAwdlStopDuringRekey();
    wifi_queue_test::testDeferredRadioDown();
    wifi_queue_test::testHotspotHandoff();
    wifi_queue_test::testAwdlTargetDuringJoin();
    wifi_queue_test::testDebugReadiness();
    wifi_queue_test::testDisconnectOrdering();
    wifi_queue_test::testSaeConfirmOrdering();
    wifi_queue_test::testDirectedJoinCancellation();
    wifi_queue_test::testManualJoinOrdering();
    wifi_queue_test::testManualCancellationLifetime();
    wifi_queue_test::testManualInternalFailure();
    wifi_queue_test::testIntermediateJoinOwnership();
    wifi_queue_test::testPreparedJoinIdentity();
    wifi_queue_test::testRetiringLinkLoss();
    wifi_queue_test::testRawActionSequence();
    wifi_queue_test::testBlockedJoinDrain();
    wifi_queue_test::testJoinDrainOwnership();
    wifi_queue_test::testSerialLeaveOrdering();
    wifi_queue_test::testAssociationEventDuringRecovery();
    wifi_queue_test::testRejectedHandoff();
    wifi_queue_test::testUiCancellationDelivery();
    wifi_queue_test::testDetachedAfterRejectedJoin();
    wifi_queue_test::testSerialCancelQuery();
    wifi_queue_test::testJoinTimeoutDrain();
    wifi_queue_test::testTerminalJoinOwnership();
    wifi_queue_test::testRealCompletionAndManualJoin();
    wifi_queue_test::testFirstBringupRetry();
    wifi_queue_test::testSocWake();
    testJoinBssSelection();
    testHotspotScanCacheAndQueue();
    testConsoleLineInLog();
    testBootAndRestartTickets();
    testWpssRestart();
    testWifiRecovery();
    testRestartIsTold();
    testAwdlQuiesceDuringRestart();
    testScanCacheRefresh();
    testScanCoverage();
    testKickoutFailover();
    testFullCacheRevalidationGuard();
    testBssRevalidationGuard();
    testBssGuardAfterChannelMove();
    testPowersave();
    testAuthTxTracker();
    testBssChannelGrid();
    testBssPrimaryChannelAndBleed();
    testTxDoorbell();
    testWmiPeerServices();
    testAwdlCommandReplies();
    testMgmtCompletionOwner();
    testWmiFrameSlots();
    testWmiPreflightLengths();
    testStaStartReply();
    testStaCloseAndWait();
    testRxMgmtPending();
    testHtcWireCredits();
    testCeHtcWmiWire();
    testDpAndHttCodecs();
    testWpa2And80211Loopback();
    testEapolSource();
    testApple80211Abi();
    testHttAddbaAndReoCmd();
    testWpa3Interop();
    testWpa3SaePmfAndHe160();
    testDebugHandoff();
    testWifiFirstFault();
    testWifiDiagAndVrmAgg();
    testIfOutputCountsEachByteOnce();
    testIfInputCountsEachByteOnce();
    std::printf("PASS: real-source Mac host suite (CE/HTC/WMI 13 cmds + DP/HTT + REO-ADDBA + WPA2/WPA3-SAE/PMF + HE160 + Apple80211 26C5035r + first fault + SSR/AWDL + WPSS boot/restart/WLFW) 100%% GREEN!\n");
    return 0;
}
