// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Front (SC820CS 8MP) & Rear (SC1320CS 13MP) Camera Driver
// (Phase 2 RO probe + Phase 3 zero-firmware CSIPHY/CSID0/TFE0 RAW10 streaming + Phase 4 IOKit bridge).
#ifndef OPD2515_CAMERA_H
#define OPD2515_CAMERA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void opd2515_camera_init(void);
void opd2515_camera_set_screen_off(int off);
void opd2515_camera_emergency_off(void);
// The setting camera.af: 1 (default) = the rear camera focuses by itself, 0 = its focus motor is not used.
void opd2515_camera_set_af(uint32_t on);
// Tap-to-focus ROI: packed = (xPct << 8) | yPct in upright [1..99], 0 = reset to center (50,50).
int      opd2515_camera_tap_focus(uint32_t packed);
uint32_t opd2515_camera_get_af_roi(void);
// The setting camera.both, for programs that start later: 1 (default) = front and rear camera may run at the same time, 0 = one stops the
// other. A program that runs goes on as it began.
void opd2515_camera_set_both(uint32_t on);
// The setting camera.irq, from the next start of a camera on: 1 (default) = its thread sleeps until the receiver reports a finished
// picture, 0 = it looks every millisecond.
void opd2515_camera_set_irq(uint32_t on);
// The setting camera.auto, at once: 0 (default) = stepAutoExposureSmooth at every sixth picture, 1 = the exposure of
// Opd2515CameraExposure.h at every picture. camera.hz, for that one: the mains the lamps are on, 50 or 60, 0 (default) = it finds out.
void opd2515_camera_set_auto(uint32_t on);
void opd2515_camera_set_hz(uint32_t hz);
// The setting camera.picture, at once: a sum of CamPicture. The camera extension reads it with each picture, the driver does nothing
// with it.
void opd2515_camera_set_picture(uint32_t parts);

// Bridge for Opd2515CameraService (IOUserClient -> kernel streaming engine)
int  opd2515_camera_uc_get_caps(uint64_t out[4]);
// *stream: number of the stream, for the calls below. There 0 = any stream that runs.
int  opd2515_camera_uc_start(uint32_t cam_id, uint32_t mode, uint64_t out[4], uint32_t *stream);
void opd2515_camera_uc_stop(uint32_t stream);
int  opd2515_camera_uc_wait_frame(uint32_t stream, uint64_t last_seq, uint32_t timeout_ms, uint64_t out[4]);
int  opd2515_camera_uc_get_stats(uint32_t stream, uint64_t out[4]);
void *opd2515_camera_uc_get_shm_desc(uint32_t ring); // returns IOBufferMemoryDescriptor* (not retained), null = there is none yet

// Publisher implemented in Opd2515CameraService.cpp
void opd2515_camera_publish_service(void);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_CAMERA_H
