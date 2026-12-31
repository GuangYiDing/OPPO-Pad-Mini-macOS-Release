/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean C ABI bridge between Opd2515WifiAwdl.cpp (macOS awdl0 IOCTL/ND6ALT/IOUC),
 * Opd2515Ethernet.cpp (awdl0 virtual NIC), and Opd2515Wifi.cpp (WCN7750 SNOC vdev 1).
 * Pure C types only so both kernel and host ASan/UBSan tests compile identically. */
#ifndef OPD2515_WIFI_AWDL_BRIDGE_H
#define OPD2515_WIFI_AWDL_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_AWDL_MAX_PEERS 16u

struct opd_awdl_peer_info {
    uint8_t  mac[6];
    int8_t   rssi_dbm;
    uint8_t  version;
    uint16_t last_freq_mhz;
    uint16_t pad0;
    uint32_t age_ms;
};

struct opd_awdl_status {
    uint8_t  enabled;
    uint8_t  sync_enabled;
    uint8_t  is_master;
    uint8_t  dist_to_master;
    uint32_t oper_mode;
    uint32_t current_freq_mhz;
    uint32_t self_metric;
    uint32_t master_metric;
    uint32_t master_counter;
    uint8_t  master_mac[6];
    uint8_t  chanseq[16];
    uint8_t  pad0[2];
    uint32_t tx_psf;
    uint32_t tx_mif;
    uint32_t rx_psf;
    uint32_t rx_mif;
    uint32_t tx_data;
    uint32_t rx_data;
    uint32_t rx_dropped;
    uint32_t peer_count;
    struct opd_awdl_peer_info peers[OPD_AWDL_MAX_PEERS];
};

struct opd_awdl_action_meta {
    uint8_t  src_mac[6];
    uint8_t  bssid[6];
    int8_t   rssi_dbm;
    uint8_t  subtype;
    uint16_t freq_mhz;
    uint64_t rx_ts_us;
};

struct opd_awdl_driver_events {
    void (*on_rx_eth)(const uint8_t *eth, size_t len);
    void (*on_state_changed)(const struct opd_awdl_status *status);
    bool (*on_link)(uint64_t ticket);
    bool (*on_sync_changed)(uint32_t role, bool post_kev); /* false if IOUC was skipped */
    void (*on_bt_coex_changed)(int ch6_active);
    void (*on_action_rx)(const struct opd_awdl_action_meta *meta,
                         const uint8_t *action_body, size_t len);
};

/* WCN7750 hardware backend entry points (implemented in Opd2515Wifi.cpp). */
void opd2515_wifi_awdl_set_events(const struct opd_awdl_driver_events *events, const uint8_t *initial_mac);
int  opd2515_wifi_awdl_configure(int enable, uint32_t oper_mode);
int  opd2515_wifi_awdl_set_chanseq(const uint16_t *freqs, size_t count);
void opd2515_wifi_awdl_status_get(struct opd_awdl_status *out);
void opd2515_wifi_awdl_country_get(char cc[3]);
void opd2515_wifi_awdl_sleep_quiesce_hw(void);
int  opd2515_wifi_awdl_tx_action(const uint8_t *dst_mac, uint32_t freq_mhz,
                                 const uint8_t *action_body, size_t len);
int  opd2515_wifi_awdl_set_service_tlvs(const uint8_t *tlvs, size_t len);
uint64_t opd2515_wifi_awdl_tx_ticket(void);
uint64_t opd2515_wifi_awdl_node_session(uint64_t *ticket, const uint8_t *peer);
int  opd2515_wifi_awdl_tx_eth(const uint8_t *eth, size_t len, uint64_t ticket);
bool opd2515_wifi_awdl_ensure_peer_hw(const uint8_t mac[6], uint64_t ticket, bool posted);
void opd2515_wifi_awdl_peers_changed(void);
enum opd_awdl_peer_result { OPD_AWDL_PEER_QUEUED, OPD_AWDL_PEER_CANCELLED, OPD_AWDL_PEER_EXPIRED, OPD_AWDL_PEER_CURRENT, OPD_AWDL_PEER_EXPIRED_IDLE };
void opd2515_wifi_awdl_peer_listed(uint64_t session, const uint8_t mac[6], const uint8_t *evicted);
bool opd2515_wifi_awdl_finish_peer_hw(const uint8_t mac[6], uint64_t session, enum opd_awdl_peer_result result);
void opd2515_wifi_awdl_drain_nodes(void);
bool opd2515_wifi_awdl_get_mac(uint8_t out[6]);
int  opd2515_wifi_awdl_begin_mac(const uint8_t mac[6]); /* 0 unchanged, 1 apply, negative errno */
void opd2515_wifi_awdl_end_mac(const uint8_t *applied);

/* Opd2515WifiAwdl.cpp lifecycle entry points. */
void opd2515_wifi_awdl_start(const uint8_t primary_mac[6]);
void opd2515_wifi_awdl_sleep_quiesce(void);
void opd2515_wifi_awdl_radio_power(int on);
void opd2515_wifi_awdl_dump_stats(void);

/* Opd2515Ethernet.cpp awdl0 virtual NIC hooks. */
bool  opd2515_ethernet_awdl_attach(int (*output)(void *mbuf),
                                   int (*request)(unsigned long, void *),
                                   int (*kernelRequest)(unsigned long, void *, void *, uint32_t));
bool  opd2515_ethernet_awdl_link(uint64_t ticket);
uint64_t opd2515_ethernet_awdl_link_ticket(void);
void *opd2515_ethernet_awdl_ifnet(void);
bool  opd2515_ethernet_awdl_mac(uint8_t out[6]);
void  opd2515_ethernet_awdl_post_event(uint32_t code, const void *payload, size_t length);
void  opd2515_ethernet_awdl_retry_sync(uint32_t role);

/* Derive the initial local unicast address once from the primary MAC.
 * Ethernet initialises in place. An accepted system address supersedes it. */
static inline void opd_awdl_derive_mac(const uint8_t primary[6], uint8_t out[6]) {
    out[0] = (uint8_t)(((primary[0] ^ 0x04u) & 0xfcu) | 0x02u);
    for (unsigned i = 1; i < 6; ++i) out[i] = primary[i];
}

/* A zero setter resets to the immutable board address. The actual address
 * proposed to ifnet must also be the one used to create the vdev. */
static inline const uint8_t *opd_awdl_resolve_mac(const uint8_t proposed[6], const uint8_t board[6]) {
    return (proposed[0] | proposed[1] | proposed[2] | proposed[3] | proposed[4] | proposed[5]) ? proposed : board;
}

static inline uint64_t opd_awdl_link_current(const uint64_t *published) {
    const uint64_t id = __atomic_load_n(published, __ATOMIC_ACQUIRE);
    return id == UINT64_MAX ? 0 : id;
}

#ifdef __cplusplus
}

/* Publish a known DOWN before the worker is allowed to publish UP. */
template <class Update>
static inline void opd_awdl_link_enable(bool *enabled, Update update) {
    if (__atomic_load_n(enabled, __ATOMIC_ACQUIRE)) return;
    update(false);
    __atomic_store_n(enabled, true, __ATOMIC_RELEASE);
}

/* The worker is the sole UP writer. disable() can run inside setLinkStatus,
 * even followed by enable(). Its store of zero must cancel this claim. */
template <class Update>
static inline bool opd_awdl_link_up(uint64_t *published, uint64_t ticket, Update update) {
    uint64_t claim = UINT64_MAX;
    // Acquire a preceding disable's zero before checking fEnabled.
    (void)__atomic_exchange_n(published, claim, __ATOMIC_ACQ_REL);
    const bool ok = update(true);
    if (__atomic_compare_exchange_n(published, &claim, ok ? ticket : 0,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return ok;
    // A late setLinkStatus(UP) may have run after disable's DOWN.
    if (ok) update(false);
    return false;
}
#endif

#endif /* OPD2515_WIFI_AWDL_BRIDGE_H */
