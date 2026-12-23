// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_MAX_BIQUADS_PER_CH 16

typedef enum {
    OPD_BANK_MEDIA = 0,
    OPD_BANK_VOCAL = 1,
    OPD_BANK_COUNT = 2,
} OpdFilterBankId;

typedef struct {
    double b0;
    double b1;
    double b2;
    double a1;
    double a2;
} OpdBiquadCoeffs;

typedef enum {
    OPD_PRESET_NATURAL_MUSIC = 0, // Media bank + warm body + PowerBass + musical loudness (default)
    OPD_PRESET_PURE_HIFI     = 1, // Media bank + subtle warmth + ZERO compression (peak safety limiter only)
    OPD_PRESET_CINEMA_FULL   = 2, // Media bank + fuller PowerBass + ColorOS-like loudness + subtle width
    OPD_PRESET_VOCAL_CLEAR   = 3, // Vocal bank + voice presence & leveling
} OpdAudioPreset;

typedef enum {
    OPD_COMP_OFF   = 0,
    OPD_COMP_LIGHT = 1,
    OPD_COMP_FULL  = 2,
} OpdCompLevel;

typedef enum {
    OPD_BASS_OFF    = 0,
    OPD_BASS_GENTLE = 1,
    OPD_BASS_MEDIUM = 2,
    OPD_BASS_STRONG = 3,
} OpdBassLevel;

typedef enum {
    OPD_PROTECT_OFF      = 0, // No hardware-volume ceiling scaling (standard -0.5 dBFS peak limiter only)
    OPD_PROTECT_RELAXED  = 1, // -10.5 dB safe hardware peak ceiling (louder max, slight headroom)
    OPD_PROTECT_STANDARD = 2, // -12.0 dB safe hardware peak ceiling + adaptive excursion HPF (default)
    OPD_PROTECT_STRICT   = 3, // -13.0 dB safe hardware peak ceiling (extra clean margin at 16/16 max)
} OpdProtectLevel;

typedef struct {
    int preset;        // OpdAudioPreset
    int comp_level;    // OpdCompLevel
    int bass_level;    // OpdBassLevel
    int bypass;        // 1 = bit-exact bypass (for glitch-free A/B)
    int protect_level; // OpdProtectLevel
} OpdDspParams;

typedef struct {
    float input_rms_db;
    float output_rms_db;
    float gain_reduction_db;
    float active_ceiling_db; // <= 0.0 dBFS digital ceiling enforced by hardware-volume protection
    uint64_t frames_processed;
    uint64_t callbacks_count;
} OpdDspMeters;

typedef struct {
    float tap_rms_db;
    uint64_t tap_callbacks;
    uint64_t out_callbacks;
    uint64_t fill_frames;
    uint64_t underruns;
    uint64_t overruns;
} OpdRingStats;

void opd_dsp_init(double sample_rate);
void opd_dsp_reset(void);
void opd_dsp_set_params(OpdDspParams params);
OpdDspParams opd_dsp_get_params(void);
void opd_dsp_set_hw_volume_db(float hw_vol_db);
float opd_dsp_get_hw_volume_db(void);
void opd_dsp_get_meters(OpdDspMeters *out_meters);

// Runtime dynamic speaker calibration filter bank API (lock-free seqlock handoff to audio thread).
// Zero proprietary OEM coefficients are compiled into the binary; callers load user-extracted
// `speaker_calib.json` at runtime. Unstable or non-finite biquads are rejected fail-closed.
bool opd_dsp_is_biquad_stable(const OpdBiquadCoeffs *c);
bool opd_dsp_set_filter_bank(int bank_id,
                             const OpdBiquadCoeffs *left, int left_count,
                             const OpdBiquadCoeffs *right, int right_count);
void opd_dsp_clear_filter_banks(void);
bool opd_dsp_has_calibration(void);
int  opd_dsp_get_bank_stage_count(int bank_id, int channel); // channel: 0=L, 1=R

// Lock-free SPSC stereo Float32 ring buffer bridging Tap Input IOProc -> Direct Speaker Output IOProc.
void opd_ring_reset(void);
void opd_ring_push_interleaved_f32(const float *in_lr, uint32_t frame_count);
void opd_ring_push_planar_f32(const float *in_l, const float *in_r, uint32_t frame_count);
void opd_ring_pop_and_process_interleaved_f32(float *out_lr, uint32_t frame_count);
void opd_ring_pop_and_process_planar_f32(float *out_l, float *out_r, uint32_t frame_count);
void opd_ring_get_stats(OpdRingStats *out_stats);

// Real-time lock-free stereo Float32 processing (in-place or out-of-place).
// Zero allocations, zero locks, safe for CoreAudio real-time IOProc thread.
void opd_dsp_process_interleaved_f32(const float *in_lr, float *out_lr, uint32_t frame_count);
void opd_dsp_process_planar_f32(const float *in_l, const float *in_r,
                                float *out_l, float *out_r, uint32_t frame_count);

#ifdef __cplusplus
}
#endif
