// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515) macOS 27.3 software AWDL (awdl0) kernel glue:
//   - Attaches to Opd2515Ethernet's awdl0 virtual NIC (boot-arg awdl=1)
//   - Bridges Apple80211 AWDL IOCTLs, IOUC 64 KiB event pipe, and BSD mbuf TX/RX
//     to WCN7750 SNOC vdev 1 (Opd2515Wifi.cpp)
//   - Injects IPv6 ND6ALT neighbors via ifnet_notice_node_presence/absence() lock-free
//   - Blocks new sends on sleep or radio OFF and lets the worker finish teardown
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>
#include <net/kpi_interface.h>
#include <net/if_dl.h>
#include <net/if_types.h>
extern "C" {
#include <net/bpf.h>
}
#include <stdint.h>
#include <string.h>

#include "Opd2515Wifi.h"
#include "Opd2515WifiAwdlBridge.h"
#include "Opd2515WifiAwdlReceipt.h"
#include "Opd2515WifiAwdlObserve.h"
#include "Opd2515WifiAwdlCore.h"
#include "Opd2515WifiDiagProto.h"
#include "Opd2515AwdlProto.h"

#define OPD_AWDL_SIOCSA80211 0x802869c8UL
#define OPD_AWDL_SIOCGA80211 0xc02869c9UL

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
int  opd2515_awdl_kev_post(struct kev_msg *) __asm__("_kev_post_msg");
// KERNEL_PRIVATE in <net/kpi_interface.h>; verified exported in built kernel.macho.
errno_t ifnet_notice_node_presence(ifnet_t ifp, struct sockaddr *sa, int32_t rssi, int lqm, int npm,
                                   u_int8_t srvinfo[48]);
errno_t ifnet_notice_node_absence(ifnet_t ifp, struct sockaddr *sa);
}

namespace opd_awdl_observe { static uint32_t levels(); }

namespace {

struct apple80211req_awdl {
    char        req_if_name[16];
    int32_t     req_type;
    int32_t     req_val;
    uint32_t    req_len;
    uint32_t    req_kernel;
    user_addr_t req_data;
};
static_assert(sizeof(apple80211req_awdl) == 40 && __builtin_offsetof(apple80211req_awdl, req_data) == 32,
              "apple80211req layout");

IOLock *gAwdlLock = nullptr;
bool gAwdlStarted = false;
sheng_awdl_ioctl_state *gAwdlState = nullptr;
// Lock ordering: ioctl -> Wi-Fi queue -> node -> publication, never reverse.
// NEVER hold these locks across ifnet_notice_node_presence/absence().
IOLock *gAwdlNodeLock = nullptr;
sheng_awdl_nodes *gAwdlNodes = nullptr;
uint32_t gAwdlNodeLogCount = 0u;
constexpr uint32_t kAwdlDiagLogLimit = 64u;
uint32_t gAwdlLogged[1024 / 32] = {};
uint32_t gAwdlCtrlLogCount = 0u;
uint32_t gAwdlStateLogCount = 0u;
uint32_t gAwdlTxCount = 0u, gAwdlTxDrop = 0u, gAwdlRxCount = 0u, gAwdlRxDrop = 0u;
uint32_t gAwdlAfRxCount = 0u, gAwdlAfRxDrop = 0u;

bool isKeyAwdlCtrlType(int32_t type) {
    switch (type) {
    case SHENG_A80211_AWDL_SYNC_ENABLED:   // 117
    case SHENG_A80211_AWDL_SERVICE_PARAMS: // 119
    case SHENG_A80211_AWDL_PEER_SVC_REQ:   // 120
    case SHENG_A80211_AWDL_OOB_REQ:        // 149
    case SHENG_A80211_AWDL_SERVICES:       // 162
    case SHENG_A80211_AWDL_PEER_TRAFFIC:   // 164
    case SHENG_A80211_AWDL_OPER_MODE:      // 217
    case SHENG_A80211_AWDL_OOB_AUTO_REQ:   // 225
    case SHENG_A80211_AWDL_TX_ACTION:      // 229 (AWDL_ADVERTISERS)
        return true;
    default:
        return false;
    }
}

void postAwdlKev(uint32_t code, const void *payload, size_t length) {
    if (code != SHENG_A80211_EV_AWDL_AF_RX) {
        char name[16] = "awdl0";
        struct kev_msg msg;
        memset(&msg, 0, sizeof(msg));
        msg.vendor_code = KEV_VENDOR_APPLE;
        msg.kev_class = 6;
        msg.kev_subclass = 1;
        msg.event_code = code;
        msg.dv[0].data_length = sizeof(name);
        msg.dv[0].data_ptr = name;
        if (payload && length > 0u) {
            msg.dv[1].data_length = static_cast<uint32_t>(length);
            msg.dv[1].data_ptr = const_cast<void *>(payload);
        }
        const int error = opd2515_awdl_kev_post(&msg);
        if (error) {
            sm8845_usbcon_printf("[awdl-k] kev event %u bytes %u -> %d\r\n",
                                 code, static_cast<unsigned>(length), error);
        }
    }
}

void postAwdlEvent(void *, uint32_t code, const void *payload, size_t length) {
    postAwdlKev(code, payload, length);
    opd2515_ethernet_awdl_post_event(code, payload, length);
}

int opsConfigure(void *, int enable, uint32_t oper_mode) {
    return opd2515_wifi_awdl_configure(enable, oper_mode);
}

int opsSetChanseq(void *, const uint16_t *freqs, size_t count) {
    return opd2515_wifi_awdl_set_chanseq(freqs, count);
}

void opsStatusGet(void *, struct opd_awdl_status *out) {
    opd2515_wifi_awdl_status_get(out);
}

void opsCountryGet(void *, char cc[3]) {
    // Inspect cached AP beacons' 802.11d Country IE (id 7) first so CN social channels
    // (Ch 149 + Ch 6) activate immediately on boot, falling back to firmware regulatory country.
    cc[0] = 'X';
    cc[1] = 'X';
    cc[2] = '\0';
    int best = -200;
    Opd2515WifiBss *b = static_cast<Opd2515WifiBss *>(IOMallocData(sizeof(Opd2515WifiBss)));
    if (b) {
        memset(b, 0, sizeof(*b));
        int n = opd2515_wifi_bss_count();
        for (int i = 0; i < n; ++i) {
            if (!opd2515_wifi_bss_get(i, b) || b->rssiDbm <= best) continue;
            unsigned ieLen = b->ieLen <= sizeof(b->ie) ? b->ieLen : static_cast<unsigned>(sizeof(b->ie));
            for (unsigned o = 0u; o + 2u <= ieLen && o + 2u + b->ie[o + 1u] <= ieLen; o += 2u + b->ie[o + 1u]) {
                if (b->ie[o] == 7u && b->ie[o + 1u] >= 2u &&
                    b->ie[o + 2u] >= 'A' && b->ie[o + 2u] <= 'Z' &&
                    b->ie[o + 3u] >= 'A' && b->ie[o + 3u] <= 'Z') {
                    cc[0] = static_cast<char>(b->ie[o + 2u]);
                    cc[1] = static_cast<char>(b->ie[o + 3u]);
                    best = b->rssiDbm;
                    break;
                }
            }
        }
        IOFreeData(b, sizeof(Opd2515WifiBss));
    }
    if (best == -200) {
        char fw[3] = { 'X', 'X', '\0' };
        opd2515_wifi_awdl_country_get(fw);
        if (fw[0] >= 'A' && fw[0] <= 'Z' && fw[1] >= 'A' && fw[1] <= 'Z') {
            cc[0] = fw[0];
            cc[1] = fw[1];
        }
    }
}

void opsSleepQuiesce(void *) {
    opd2515_wifi_awdl_sleep_quiesce_hw();
}

void opsWakeWorker(void *) {
    // Opd2515Wifi worker ticks every 5ms when active; no extra wake needed.
}

int opsTxAction(void *, const uint8_t *dst_mac, uint32_t freq_mhz, const uint8_t *action_body, size_t len) {
    return opd2515_wifi_awdl_tx_action(dst_mac, freq_mhz, action_body, len);
}

int opsSetServiceTlvs(void *, const uint8_t *tlvs, size_t len) {
    return opd2515_wifi_awdl_set_service_tlvs(tlvs, len);
}

void opsPresenceDone(void *, const uint8_t mac[6]) {
    if (!gAwdlNodeLock || !gAwdlNodes || !mac) return;
    IOLockLock(gAwdlNodeLock);
    const uint64_t session = opd2515_wifi_awdl_node_session(nullptr, mac);
    if (session) {
        if (session != gAwdlNodes->session) sheng_awdl_nodes_down(gAwdlNodes, session);
        sheng_awdl_nodes_ppp_done(gAwdlNodes, mac);
    }
    IOLockUnlock(gAwdlNodeLock);
    // The worker admits all 415s from the same snapshot, before draining a slot.
    if (session) {
        opd2515_wifi_awdl_peers_changed();
        if (opd_awdl_watch::receiptLive())
            opd_awdl_watch::systemRequest(opd_awdl_watch::Receipt::Presence, 415u);
    }
}

// Do not put the sockaddr and logging arguments on the event batch frame.
__attribute__((noinline))
errno_t notifyAwdlNode(ifnet_t ifp, const sheng_awdl_node_event &event, uint32_t drops) {
    errno_t rc = ENXIO;
    if (ifp) {
        struct sockaddr_dl sdl;
        memset(&sdl, 0, sizeof(sdl));
        sdl.sdl_len = sizeof(sdl);
        sdl.sdl_family = AF_LINK;
        sdl.sdl_index = static_cast<u_short>(ifnet_index(ifp));
        sdl.sdl_type = IFT_ETHER;
        sdl.sdl_alen = 6;
        memcpy(LLADDR(&sdl), event.mac, 6u);
        if (event.kind == SHENG_AWDL_NODE_PRESENT) {
            u_int8_t srvinfo[48];
            memset(srvinfo, 0, sizeof(srvinfo));
            rc = ifnet_notice_node_presence(ifp, reinterpret_cast<struct sockaddr *>(&sdl),
                                            event.rssi, 100, 100, srvinfo);
        } else {
            rc = ifnet_notice_node_absence(ifp, reinterpret_cast<struct sockaddr *>(&sdl));
        }
    }
    uint32_t cur = __atomic_load_n(&gAwdlNodeLogCount, __ATOMIC_RELAXED);
    if (cur < kAwdlDiagLogLimit &&
        __atomic_compare_exchange_n(&gAwdlNodeLogCount, &cur, cur + 1u, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        sm8845_usbcon_printf("[awdl-k] node %s %02x:%02x:%02x:%02x:%02x:%02x rssi=%d rc=%d drops=%u\r\n",
                             event.kind == SHENG_AWDL_NODE_PRESENT ? "presence" : "absence",
                             event.mac[0], event.mac[1], event.mac[2],
                             event.mac[3], event.mac[4], event.mac[5],
                             static_cast<int>(event.rssi), static_cast<int>(rc),
                             static_cast<unsigned>(drops));
    }
    return rc;
}

// Hands queued neighbour events to XNU IPv6 ND6ALT stack. NEVER hold gAwdlLock or gAwdlNodeLock!
__attribute__((noinline))
void drainAwdlNodes() {
    if (!gAwdlNodeLock || !gAwdlNodes) return;
    sheng_awdl_node_event evs[SHENG_AWDL_MAX_NODE_EVENTS];
    IOLockLock(gAwdlNodeLock);
    while (const uint32_t n = sheng_awdl_nodes_take_events(gAwdlNodes, evs, SHENG_AWDL_MAX_NODE_EVENTS)) {
        const uint32_t drops = gAwdlNodes->event_drops;
        const uint64_t session = gAwdlNodes->session;
        IOLockUnlock(gAwdlNodeLock);
        ifnet_t ifp = static_cast<ifnet_t>(opd2515_ethernet_awdl_ifnet());
        bool refresh = false;
        auto activeTicket = [&]() -> uint64_t {
            uint64_t ticket;
            if (session != opd2515_wifi_awdl_node_session(&ticket, nullptr)) return 0;
            if (ticket && ticket == opd2515_ethernet_awdl_link_ticket()) return ticket;
            refresh = true;
            return 0;
        };
        for (uint32_t i = 0u; i < n; ++i) {
            if (evs[i].kind == SHENG_AWDL_NODE_PRESENT) {
                if (evs[i].needs_hw) {
                    const uint64_t ticket = activeTicket();
                    if (!ticket) continue;
                    if (!opd2515_wifi_awdl_ensure_peer_hw(evs[i].mac, ticket, true)) continue;
                }
                // The hardware request can wait for the Wi-Fi lock. Check again at handoff.
                IOLockLock(gAwdlNodeLock);
                const bool send = session == gAwdlNodes->session && activeTicket() && ifp &&
                                  sheng_awdl_nodes_claim(gAwdlNodes, evs[i].mac);
                IOLockUnlock(gAwdlNodeLock);
                if (!send) continue;
            }
            const errno_t rc = notifyAwdlNode(ifp, evs[i], drops);
            if (rc != EHOSTUNREACH || evs[i].kind != SHENG_AWDL_NODE_PRESENT) continue;
            // Retry on a later peer-list update after XNU found no scoped route.
            // Repeated frames from an already listed peer do not schedule one.
            IOLockLock(gAwdlNodeLock);
            sheng_awdl_nodes_unreachable(gAwdlNodes, session, evs[i].mac);
            IOLockUnlock(gAwdlNodeLock);
        }
        if (refresh) opd2515_wifi_awdl_peers_changed();

        IOLockLock(gAwdlNodeLock);
        sheng_awdl_nodes_finish_batch(gAwdlNodes);
    }
    IOLockUnlock(gAwdlNodeLock);
}

extern "C" void opd2515_wifi_awdl_drain_nodes(void) {
    drainAwdlNodes();
}

const sheng_awdl_ops kAwdlOps = {
    nullptr,
    opsConfigure,
    opsSetChanseq,
    opsStatusGet,
    opsCountryGet,
    opsSleepQuiesce,
    postAwdlEvent,
    opsWakeWorker,
    opsTxAction,
    opsSetServiceTlvs,
    opsPresenceDone,
};

const sheng_awdl_errnos kAwdlErrnos = { EINVAL, EOPNOTSUPP };

void onAwdlRx(const uint8_t *eth, size_t len) {
    if (!eth || len < 14u || len > 1514u) { gAwdlRxDrop++; return; }
    ifnet_t ifp = static_cast<ifnet_t>(opd2515_ethernet_awdl_ifnet());
    if (!ifp) { gAwdlRxDrop++; return; }

    constexpr size_t kAlign = 2u;
    unsigned int maxchunks = 1u;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, len + kAlign, &maxchunks, &m) != 0 || !m) {
        if (mbuf_allocpacket(MBUF_DONTWAIT, len + kAlign, nullptr, &m) != 0 || !m) {
            gAwdlRxDrop++;
            return;
        }
    }
    size_t done = 0u;
    bool first = true;
    for (mbuf_t n = m; n; n = mbuf_next(n)) {
        size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
        if (first) {
            if (room < kAlign + 14u) { done = 0u; break; }
            mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + kAlign, 0);
            room -= kAlign;
            first = false;
        }
        const size_t take = (len - done) < room ? (len - done) : room;
        if (take > 0u) memcpy(mbuf_data(n), eth + done, take);
        mbuf_setlen(n, take);
        done += take;
    }
    if (done != len) {
        mbuf_freem(m);
        gAwdlRxDrop++;
        return;
    }
    mbuf_pkthdr_setlen(m, len);
    mbuf_pkthdr_setrcvif(m, ifp);
    bpf_tap_in(ifp, DLT_EN10MB, m, nullptr, 0);
    mbuf_pkthdr_setheader(m, mbuf_data(m));
    mbuf_adj(m, 14);
    const OpdIfInputStat in = opd_if_input_stat(1u, static_cast<uint32_t>(len));
    struct ifnet_stat_increment_param stats = {};
    stats.packets_in = in.packets;
    stats.bytes_in = in.bytes;
    if (ifnet_input(ifp, m, &stats) != 0) {
        gAwdlRxDrop++;
        return;
    }
    gAwdlRxCount++;
}

void onAwdlStateChanged(const struct opd_awdl_status *status) {
    if (!status) return;
    const uint64_t syncTicket = opd2515_wifi_awdl_tx_ticket();
    if (status->enabled && syncTicket && syncTicket == opd2515_ethernet_awdl_link_ticket())
        opd2515_ethernet_awdl_retry_sync(status->is_master ? 2u : 1u);
    uint32_t cur = __atomic_load_n(&gAwdlStateLogCount, __ATOMIC_RELAXED);
    if (cur < kAwdlDiagLogLimit &&
        __atomic_compare_exchange_n(&gAwdlStateLogCount, &cur, cur + 1u, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        sm8845_usbcon_printf(
            "[awdl-k] state enabled=%u is_master=%u peers=%u tx_psf=%u rx_psf=%u tx_mif=%u rx_mif=%u tx_data=%u rx_data=%u\r\n",
            static_cast<unsigned>(status->enabled),
            static_cast<unsigned>(status->is_master),
            static_cast<unsigned>(status->peer_count),
            static_cast<unsigned>(status->tx_psf),
            static_cast<unsigned>(status->rx_psf),
            static_cast<unsigned>(status->tx_mif),
            static_cast<unsigned>(status->rx_mif),
            static_cast<unsigned>(status->tx_data),
            static_cast<unsigned>(status->rx_data));
    }
    if (gAwdlNodeLock && gAwdlNodes) {
        IOLockLock(gAwdlNodeLock);
        uint64_t ticket;
        const uint64_t session = opd2515_wifi_awdl_node_session(&ticket, nullptr);
        if (session != gAwdlNodes->session) sheng_awdl_nodes_down(gAwdlNodes, session);
        const bool active = ticket && ticket == opd2515_ethernet_awdl_link_ticket();
        if (active) sheng_awdl_nodes_update(gAwdlNodes, status);
        IOLockUnlock(gAwdlNodeLock);
        // A failed MAC change can reopen the same ticket without a new link event.
        if (session && !active) opd2515_wifi_awdl_peers_changed();
        drainAwdlNodes();
    }
}

void clearAwdlNodes(bool linkChange = false) {
    if (gAwdlNodeLock && gAwdlNodes) {
        IOLockLock(gAwdlNodeLock);
        sheng_awdl_nodes_down(gAwdlNodes, linkChange ? opd2515_wifi_awdl_node_session(nullptr, nullptr) : 0);
        IOLockUnlock(gAwdlNodeLock);
        drainAwdlNodes();
    }
}

bool onAwdlLink(uint64_t ticket) {
    if (!ticket) clearAwdlNodes(true);
    if (!opd2515_ethernet_awdl_link(ticket)) return false;
    // Keep the first peer snapshot owed even if SYNC is interrupted after UP.
    if (ticket) opd2515_wifi_awdl_peers_changed();
    return true;
}

bool onAwdlSyncChanged(uint32_t role, bool postKev) {
    if (postKev) postAwdlKev(SHENG_A80211_EV_AWDL_SYNC_STATE, &role, sizeof(role));
    // A KEV handler can revoke the link before the IOUC path runs.
    if (role) {
        const uint64_t ticket = opd2515_wifi_awdl_tx_ticket();
        if (!ticket || ticket != opd2515_ethernet_awdl_link_ticket()) return false;
    }
    opd2515_ethernet_awdl_post_event(SHENG_A80211_EV_AWDL_SYNC_STATE, &role, sizeof(role));
    return true;
}

void onAwdlBtCoexChanged(int) {
    // WCN7750 hardware PTA handles BT/Wi-Fi Ch 6 coexistence on-chip.
}

void onAwdlActionRx(const struct opd_awdl_action_meta *meta,
                    const uint8_t *action_body, size_t len) {
    if (!meta || !action_body || len < 16u || len > SHENG_AWDL_AF_RX_MAX_BODY) {
        gAwdlAfRxDrop++;
        return;
    }
    const size_t total = SHENG_AWDL_ACT_FRM_HDR_BYTES + len;
    uint8_t *ev = static_cast<uint8_t *>(IOMallocData(total));
    if (!ev) {
        gAwdlAfRxDrop++;
        return;
    }
    size_t outLen = 0u;
    if (sheng_awdl_build_af_rx_event(meta, action_body, len, ev, total, &outLen)) {
        postAwdlEvent(nullptr, SHENG_A80211_EV_AWDL_AF_RX, ev, outLen);
        gAwdlAfRxCount++;
    } else {
        gAwdlAfRxDrop++;
    }
    IOFreeData(ev, total);
}

const struct opd_awdl_driver_events kAwdlDriverEvents = {
    onAwdlRx,
    onAwdlStateChanged,
    onAwdlLink,
    onAwdlSyncChanged,
    onAwdlBtCoexChanged,
    onAwdlActionRx,
};

int awdlOutput(void *mbufPtr) {
    mbuf_t m = static_cast<mbuf_t>(mbufPtr);
    if (!m) return EINVAL;
    const uint64_t ticket = opd_awdl_watch::queueTicket();
    const size_t len = mbuf_pkthdr_len(m);
    ifnet_t ifp = static_cast<ifnet_t>(opd2515_ethernet_awdl_ifnet());
    int err = EINVAL;
    if (!ticket) err = ENETDOWN;
    else if (len >= 14u && len <= 1514u) {
        uint8_t *flat = static_cast<uint8_t *>(IOMallocData(len));
        if (!flat) {
            err = ENOMEM;
        } else {
            if (mbuf_copydata(m, 0, len, flat) == 0) {
                int rc = opd2515_wifi_awdl_tx_eth(flat, len, ticket);
                if (rc == 0) {
                    gAwdlTxCount++;
                    err = 0;
                } else {
                    err = rc == -EINVAL ? EINVAL : rc == -ENETDOWN ? ENETDOWN : ENOBUFS;
                }
            }
            IOFreeData(flat, len);
        }
    }
    mbuf_freem(m);
    if (err != 0) gAwdlTxDrop++;
    const OpdIfOutputStat stat = opd_if_output_stat(err == 0);
    if (ifp) ifnet_stat_increment_out(ifp, stat.packets, stat.bytes, stat.errors);
    return err;
}

__attribute__((noinline))
int dispatchAwdlRequest(unsigned long cmd, apple80211req_awdl *rq, void *kernelBuf, uint32_t kernelLen) {
    if (!gAwdlLock || !gAwdlState) return ENXIO;
    if (!rq || (cmd != OPD_AWDL_SIOCSA80211 && cmd != OPD_AWDL_SIOCGA80211)) return EINVAL;
    const bool isSet = (cmd == OPD_AWDL_SIOCSA80211);
    constexpr uint32_t kMaxBuf = 0x3c00u;

    uint8_t *scratch = nullptr;
    uint8_t *buf = nullptr;
    uint32_t cap = 0u;
    uint32_t reqLen = kernelBuf ? kernelLen : rq->req_len;
    if (reqLen > kMaxBuf) reqLen = kMaxBuf;

    if (kernelBuf) {
        buf = static_cast<uint8_t *>(kernelBuf);
        cap = reqLen;
    } else if (rq->req_data && reqLen > 0u) {
        scratch = static_cast<uint8_t *>(IOMallocData(reqLen));
        if (!scratch) return ENOMEM;
        if (isSet) {
            if (copyin(rq->req_data, scratch, reqLen) != 0) {
                IOFreeData(scratch, reqLen);
                return EFAULT;
            }
        } else {
            memset(scratch, 0, reqLen);
        }
        buf = scratch;
        cap = reqLen;
    }

    const bool isKeyCtrlSet = isSet && isKeyAwdlCtrlType(rq->req_type);
    bool hasWord4 = false;
    uint32_t word4 = 0u;
    if (isKeyCtrlSet &&
        (rq->req_type == SHENG_A80211_AWDL_SYNC_ENABLED ||
         rq->req_type == SHENG_A80211_AWDL_OPER_MODE) &&
        buf && reqLen >= 8u && cap >= 8u) {
        memcpy(&word4, buf + 4, sizeof(word4));
        hasWord4 = true;
    }

    int32_t reqVal = rq->req_val;
    uint32_t outLen = reqLen;
    int rc = 0;
    bool logCtrlSet = false;

    IOLockLock(gAwdlLock);
    const bool sync = rq->req_type == SHENG_A80211_AWDL_SYNC_ENABLED;
    const auto observation = isSet ? opd_awdl_observe::session() : 0;
    const bool paused = isSet && opd_awdl_watch::receiptLive();
    const bool track = (observation || paused) && (sync || rq->req_type == SHENG_A80211_AWDL_PEER_SVC_REQ ||
                                                   rq->req_type == SHENG_A80211_AWDL_PEER_TRAFFIC);
    const auto oldLevels = track ? opd_awdl_observe::levels() : 0;
    if (paused && uint32_t(rq->req_type) > UINT16_MAX) opd_awdl_watch::input(opd_awdl_watch::Receipt::Other);
    if ((observation || paused) && opd_awdl_observe::isResolveSet(rq->req_type, buf, cap)) {
        // The core can synchronously enqueue the directed Action frame.
        opd_awdl_observe::observeSet(
            observation,
            [] { return opd_awdl_watch::Receipt::Resolve; },
            [&] { opd_awdl_observe::record(observation, opd_awdl_observe::Resolve); },
            opd_awdl_watch::receiptLive,
            [&](opd_awdl_watch::Receipt::Request kind) {
                opd_awdl_watch::systemRequest(kind, uint32_t(rq->req_type));
            });
    }
    const bool wasSync = gAwdlState->sync_requested;
    // The stored MAC is an ioctl readback only. No call into XNU needs
    // gAwdlLock to commit an accepted link address.
    if (!isSet) (void)opd2515_wifi_awdl_get_mac(gAwdlState->mac);
    uint32_t after = oldLevels;
    opd_awdl_observe::observeSet(
        track ? observation : 0,
        [&] {
            rc = sheng_awdl_handle_ioctl(gAwdlState, &kAwdlOps, &kAwdlErrnos,
                                         isSet ? 1 : 0, rq->req_type, &reqVal, &outLen, buf, cap);
            // The core may have updated its local records even if configure failed.
            if (!track) return opd_awdl_watch::Receipt::NoRequest;
            after = opd_awdl_observe::levels();
            return opd_awdl_observe::classifyWake(oldLevels, after, sync && !wasSync && gAwdlState->sync_requested);
        },
        [&] { opd_awdl_observe::recordChange(observation, oldLevels, after); },
        opd_awdl_watch::receiptLive,
        [&](opd_awdl_watch::Receipt::Request kind) {
            opd_awdl_watch::systemRequest(kind, uint32_t(rq->req_type));
        });
    if (isKeyCtrlSet && gAwdlCtrlLogCount < kAwdlDiagLogLimit) {
        gAwdlCtrlLogCount++;
        logCtrlSet = true;
    }
    IOLockUnlock(gAwdlLock);

    if (rc == 0 && !isSet) {
        rq->req_val = reqVal;
        rq->req_len = outLen;
        if (scratch && rq->req_data && outLen > 0u) {
            uint32_t n = outLen < cap ? outLen : cap;
            if (copyout(scratch, rq->req_data, n) != 0) rc = EFAULT;
        }
    }

    if (scratch) IOFreeData(scratch, cap);

    const int type = rq->req_type;
    const bool first = type >= 0 && type < 1024 && !(gAwdlLogged[type / 32] & (1u << (type % 32)));
    if (type >= 0 && type < 1024) gAwdlLogged[type / 32] |= 1u << (type % 32);
    if (logCtrlSet) {
        if (hasWord4) {
            sm8845_usbcon_printf("[awdl-k] %s ctrl-set type=%d len=%u rc=%d val=%d w4=%u\r\n",
                                 kernelBuf ? "uc" : "ioctl", type, static_cast<unsigned>(reqLen), rc,
                                 static_cast<int>(rq->req_val), static_cast<unsigned>(word4));
        } else {
            sm8845_usbcon_printf("[awdl-k] %s ctrl-set type=%d len=%u rc=%d val=%d\r\n",
                                 kernelBuf ? "uc" : "ioctl", type, static_cast<unsigned>(reqLen), rc,
                                 static_cast<int>(rq->req_val));
        }
    } else if (first || (rc != 0 && rc != EOPNOTSUPP)) {
        sm8845_usbcon_printf("[awdl-k] %s type=%d %s len=%u -> %d (out=%u val=%d)\r\n",
                             kernelBuf ? "uc" : "ioctl", type, isSet ? "set" : "get",
                             reqLen, rc, rq->req_len, rq->req_val);
    }
    return rc;
}

int awdlIoctlRequest(unsigned long cmd, void *data) {
    return dispatchAwdlRequest(cmd, static_cast<apple80211req_awdl *>(data), nullptr, 0u);
}

int awdlKernelRequest(unsigned long cmd, void *rq, void *data, uint32_t length) {
    return dispatchAwdlRequest(cmd, static_cast<apple80211req_awdl *>(rq), data, length);
}

IOReturn awdlSleepInterest(void *, void *, natural_t message, IOService *, void *, vm_size_t) {
    if (!gAwdlStarted || !gAwdlLock || !gAwdlState) return kIOReturnSuccess;
    if (message == kIOMessageSystemWillSleep) {
        opd2515_wifi_awdl_sleep_quiesce();
    } else if (message == kIOMessageSystemHasPoweredOn || message == kIOMessageSystemWillNotSleep) {
        IOLockLock(gAwdlLock);
        sheng_awdl_handle_wake(gAwdlState, &kAwdlOps);
        IOLockUnlock(gAwdlLock);
    }
    return kIOReturnSuccess;
}

}  // namespace

namespace opd_awdl_observe {
// gAwdlLock protects the local records and the service encoder's scratch.
static uint32_t levels() {
    auto &scratch = gAwdlState->svc_name;
    const auto mask = requests(*gAwdlState, scratch);
    memset(scratch, 0, sizeof(scratch));
    return mask;
}

uint32_t snapshot() {
    if (!__atomic_load_n(&gAwdlStarted, __ATOMIC_ACQUIRE) || !gAwdlState ||
        !gAwdlLock || !IOLockTryLock(gAwdlLock)) return bit(Unavailable);
    const auto &s = *gAwdlState;
    uint32_t mask = levels();
    if (!s.power_on || s.sleeping) mask |= bit(Sleep);
    if (!s.sync_enabled || s.oper_mode != SHENG_AWDL_OPER_MODE_AUTO) mask |= bit(AwdlDown);
    IOLockUnlock(gAwdlLock);
    if (!gAwdlNodes || !gAwdlNodeLock || !IOLockTryLock(gAwdlNodeLock)) return mask | bit(Unavailable);
    if (pendingHardware(*gAwdlNodes)) mask |= bit(PeerWork);
    IOLockUnlock(gAwdlNodeLock);
    return mask;
}
} // namespace opd_awdl_observe

extern "C" void opd2515_wifi_awdl_peer_listed(uint64_t session, const uint8_t mac[6], const uint8_t *evicted) {
    if (!session || !gAwdlNodeLock || !gAwdlNodes) return;
    IOLockLock(gAwdlNodeLock);
    if (session == gAwdlNodes->session) sheng_awdl_nodes_listed(gAwdlNodes, mac, evicted);
    IOLockUnlock(gAwdlNodeLock);
}

// The queue lock serializes the 415 handoff with expiry and RC cancellation.
extern "C" bool opd2515_wifi_awdl_finish_peer_hw(const uint8_t mac[6], uint64_t session, opd_awdl_peer_result result) {
    if (!session || !gAwdlNodeLock || !gAwdlNodes) return false;
    IOLockLock(gAwdlNodeLock);
    const bool matched = session == gAwdlNodes->session && sheng_awdl_nodes_finish_hw(gAwdlNodes, mac, result);
    IOLockUnlock(gAwdlNodeLock);
    return matched;
}

bool opd_awdl_watch::requested() {
    if (!gAwdlStarted || !gAwdlState || !gAwdlLock || !IOLockTryLock(gAwdlLock)) return false;
    const bool ok = gAwdlState->sync_enabled && sheng_awdl_want_active(gAwdlState);
    IOLockUnlock(gAwdlLock);
    return ok;
}

extern "C" void opd2515_wifi_awdl_sleep_quiesce(void) {
    if (!gAwdlStarted || !gAwdlLock || !gAwdlState) return;
    IOLockLock(gAwdlLock);
    sheng_awdl_handle_sleep(gAwdlState, &kAwdlOps);
    IOLockUnlock(gAwdlLock);
    clearAwdlNodes();
    sm8845_usbcon_printf("[awdl-k] sleep quiesce requested\r\n");
}

extern "C" void opd2515_wifi_awdl_radio_power(int on) {
    if (!gAwdlStarted || !gAwdlLock || !gAwdlState) return;
    IOLockLock(gAwdlLock);
    sheng_awdl_handle_radio_power(gAwdlState, &kAwdlOps, on);
    IOLockUnlock(gAwdlLock);
    if (!on) clearAwdlNodes();
}

extern "C" void opd2515_wifi_awdl_dump_stats(void) {
    sm8845_usbcon_printf(
        "[awdl-k] started=%u tx=%u(drop=%u) rx=%u(drop=%u) afRx=%u(drop=%u) ifnet=%p\r\n",
        gAwdlStarted ? 1u : 0u, gAwdlTxCount, gAwdlTxDrop, gAwdlRxCount, gAwdlRxDrop,
        gAwdlAfRxCount, gAwdlAfRxDrop, opd2515_ethernet_awdl_ifnet());
}

extern "C" void opd2515_wifi_awdl_start(const uint8_t primary_mac[6]) {
    unsigned enabled = 0u;
    if (!PE_parse_boot_argn("awdl", &enabled, sizeof(enabled)) || enabled != 1u) return;
    if (gAwdlStarted || !primary_mac) return;

    gAwdlLock = IOLockAlloc();
    if (!gAwdlLock) {
        sm8845_usbcon_printf("[awdl-k] lock allocation failed\r\n");
        return;
    }
    gAwdlState = static_cast<sheng_awdl_ioctl_state *>(IOMallocData(sizeof(*gAwdlState)));
    if (!gAwdlState) {
        IOLockFree(gAwdlLock);
        gAwdlLock = nullptr;
        sm8845_usbcon_printf("[awdl-k] state allocation failed\r\n");
        return;
    }
    sheng_awdl_state_init(gAwdlState, primary_mac);
    gAwdlNodeLock = IOLockAlloc();
    gAwdlNodes = static_cast<sheng_awdl_nodes *>(IOMallocData(sizeof(*gAwdlNodes)));
    if (gAwdlNodes) sheng_awdl_nodes_init(gAwdlNodes);
    if (!gAwdlNodeLock || !gAwdlNodes) {
        if (gAwdlNodes) IOFreeData(gAwdlNodes, sizeof(*gAwdlNodes));
        if (gAwdlNodeLock) IOLockFree(gAwdlNodeLock);
        gAwdlNodes = nullptr;
        gAwdlNodeLock = nullptr;
        sm8845_usbcon_printf("[awdl-k] neighbour table allocation failed\r\n");
    }
    uint8_t ethMac[6] = {};
    if (opd2515_ethernet_awdl_mac(ethMac)) {
        memcpy(gAwdlState->mac, ethMac, 6u);
    }

    opd2515_wifi_awdl_set_events(&kAwdlDriverEvents, gAwdlState->mac);
    if (!opd2515_ethernet_awdl_attach(awdlOutput, awdlIoctlRequest, awdlKernelRequest)) {
        opd2515_wifi_awdl_set_events(nullptr, nullptr);
        if (gAwdlNodes) IOFreeData(gAwdlNodes, sizeof(*gAwdlNodes));
        if (gAwdlNodeLock) IOLockFree(gAwdlNodeLock);
        gAwdlNodes = nullptr;
        gAwdlNodeLock = nullptr;
        IOFreeData(gAwdlState, sizeof(*gAwdlState));
        gAwdlState = nullptr;
        IOLockFree(gAwdlLock);
        gAwdlLock = nullptr;
        sm8845_usbcon_printf("[awdl-k] awdl0 Opd2515Ethernet controller not ready\r\n");
        return;
    }
    __atomic_store_n(&gAwdlStarted, true, __ATOMIC_RELEASE);
    if (IOService::getPMRootDomain()) {
        (void)registerSleepWakeInterest(awdlSleepInterest, nullptr, nullptr);
    }
    uint32_t avail = 1u;
    postAwdlEvent(nullptr, SHENG_A80211_EV_DRIVER_AVAILABLE, &avail, sizeof(avail));
    sm8845_usbcon_printf("[awdl-k] started awdl0 mac=%02x:%02x:%02x:%02x:%02x:%02x\r\n",
                         gAwdlState->mac[0], gAwdlState->mac[1], gAwdlState->mac[2],
                         gAwdlState->mac[3], gAwdlState->mac[4], gAwdlState->mac[5]);
}
