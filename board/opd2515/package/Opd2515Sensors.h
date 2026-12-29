// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): ADSP SSC Sensor Hub (IPCRTR QRTR + FastRPC + QMI SNS_CLIENT_SVC 0x190).
#ifndef OPD2515_SENSORS_H
#define OPD2515_SENSORS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void opd2515_sensors_init(void);
int  opd2515_sensors_handle_s6_cmd(const char *arg);

// Orientation & telemetry hooks for TouchHid (Phase R2) and Stage 7D sleep (Phase R3.3)
void     opd2515_sensors_set_orient_cb(void (*cb)(int32_t orient, uint32_t seq));
int32_t  opd2515_sensors_get_orient(uint32_t *out_seq);
void     opd2515_sensors_set_sleep(int sleeping);
void     opd2515_sensors_set_pickup(uint32_t on);      // screen.pickup: lifting the tablet lights the dark screen
void     opd2515_sensors_pickup_asleep(int asleep);    // the system goes to sleep, or is back
uint32_t opd2515_sensors_get_cb_fsr(void);
void     opd2515_sensors_get_health(uint8_t *out_ipcrtr_up, uint8_t *out_accel_active,
                                    uint8_t *out_sleeping, uint32_t *out_accel_samples,
                                    uint64_t *out_last_sample_ms, uint32_t *out_resume_drops);

// Non-blocking ADSP QMI SSCTL (svc 0x002b) lifecycle notification hooks for Opd2515Rproc
// (allows rprocThread to notify ADSP of peer SSR without blocking its own event loop).
int      opd2515_sensors_ssctl_begin(const char *subsys_name, uint32_t event, uint32_t driven,
                                     uint16_t *out_txn_id);
int      opd2515_sensors_ssctl_poll(uint16_t txn_id, uint16_t *out_result, uint16_t *out_err);

// AudioPD (PD=1) FastRPC reverse-tunnel for dynamic ADSP CAPIv2 modules (e.g. TFA9866 SpeakerBoost)
int  opd2515_sensors_start_audio_pd(uint32_t pd);
int  opd2515_sensors_audio_pd_ready(void);
int  opd2515_sensors_audio_pd_state(int32_t *out_err); // 0=starting, 1=ready, -1=failed
void opd2515_sensors_audio_pd_stats(uint32_t *out_reqs, uint32_t *out_opens,
                                    uint32_t *out_miss, uint32_t *out_reads,
                                    uint32_t *out_bytes);

// Registry absence is transient while the sensor thread polls for 60 s.
// Only explicit opt-out or completed automatic setup can release the gate.
enum { OPD_SNS_PENDING = 0, OPD_SNS_STARTED = 1, OPD_SNS_DISABLED = 2 };
static inline int opd2515_sensors_can_start_audio(uint32_t phase, uint32_t running,
                                                   uint32_t attached, uint32_t manual) {
    if (manual) return 0;
    return phase == OPD_SNS_DISABLED || (phase == OPD_SNS_STARTED && running && attached);
}
int opd2515_sensors_boot_settled(void);
int opd2515_smartpa_cancel_boot(void);

// Both FastRPC workers use one context bank. No waiting or lock held across
// RPCs. A losing setup fails closed and a losing teardown leaves the map up.
static inline int opd2515_frpc_begin_change(uint32_t *changing) {
    uint32_t expected = 0u;
    return __atomic_compare_exchange_n(changing, &expected, 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static inline void opd2515_frpc_end_change(uint32_t *changing) {
    __atomic_store_n(changing, 0u, __ATOMIC_RELEASE);
}
static inline int opd2515_frpc_can_unmap(uint32_t sensorOutstanding, uint32_t audioRunning,
                                        uint32_t audioAttached, uint32_t audioOutstanding) {
    return !sensorOutstanding && !audioRunning && !audioAttached && !audioOutstanding;
}

#ifdef __cplusplus
}
#endif

#endif // OPD2515_SENSORS_H
