// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// OPDTune Real-Time Speaker Acoustic Calibration DSP Engine.
// Dynamically loads user-extracted speaker biquad banks at runtime (zero hardcoded OEM data),
// paired with psychoacoustic virtual bass (PowerBass-inspired), Linkwitz-Riley 2-band
// gentle dynamics, a peak safety limiter, and a lock-free SPSC stereo Float32 ring buffer.

#include "dsp_engine.h"

#include <math.h>
#include <stdatomic.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    double b0, b1, b2, a1, a2;
    double z1, z2;
} Biquad;

static inline void bq_reset(Biquad *q) {
    q->z1 = 0.0;
    q->z2 = 0.0;
}

static inline void bq_set_raw(Biquad *q, const OpdBiquadCoeffs *c) {
    q->b0 = c->b0;
    q->b1 = c->b1;
    q->b2 = c->b2;
    q->a1 = c->a1;
    q->a2 = c->a2;
}

static inline double bq_tick(Biquad *q, double x) {
    double y = q->b0 * x + q->z1;
    q->z1 = q->b1 * x - q->a1 * y + q->z2;
    q->z2 = q->b2 * x - q->a2 * y;
    // Prevent subnormals on ARM64 if FZ isn't set
    if (fabs(q->z1) < 1e-24) q->z1 = 0.0;
    if (fabs(q->z2) < 1e-24) q->z2 = 0.0;
    return y;
}

static void bq_design_hpf(Biquad *q, double fs, double fc, double Q) {
    double w0 = 2.0 * M_PI * fc / fs;
    double cw = cos(w0), sw = sin(w0);
    double alpha = sw / (2.0 * Q);
    double a0 = 1.0 + alpha;
    q->b0 = ((1.0 + cw) * 0.5) / a0;
    q->b1 = (-(1.0 + cw)) / a0;
    q->b2 = ((1.0 + cw) * 0.5) / a0;
    q->a1 = (-2.0 * cw) / a0;
    q->a2 = (1.0 - alpha) / a0;
}

static void bq_design_lpf(Biquad *q, double fs, double fc, double Q) {
    double w0 = 2.0 * M_PI * fc / fs;
    double cw = cos(w0), sw = sin(w0);
    double alpha = sw / (2.0 * Q);
    double a0 = 1.0 + alpha;
    q->b0 = ((1.0 - cw) * 0.5) / a0;
    q->b1 = (1.0 - cw) / a0;
    q->b2 = ((1.0 - cw) * 0.5) / a0;
    q->a1 = (-2.0 * cw) / a0;
    q->a2 = (1.0 - alpha) / a0;
}

static void bq_design_peaking(Biquad *q, double fs, double fc, double Q, double gain_db) {
    double A = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * fc / fs;
    double cw = cos(w0), sw = sin(w0);
    double alpha = sw / (2.0 * Q);
    double a0 = 1.0 + alpha / A;
    q->b0 = (1.0 + alpha * A) / a0;
    q->b1 = (-2.0 * cw) / a0;
    q->b2 = (1.0 - alpha * A) / a0;
    q->a1 = (-2.0 * cw) / a0;
    q->a2 = (1.0 - alpha / A) / a0;
}

static void bq_design_highshelf(Biquad *q, double fs, double fc, double S, double gain_db) {
    double A = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * fc / fs;
    double cw = cos(w0), sw = sin(w0);
    double alpha = sw / 2.0 * sqrt((A + 1.0 / A) * (1.0 / S - 1.0) + 2.0);
    double two_sqrtA_alpha = 2.0 * sqrt(A) * alpha;
    double a0 = (A + 1.0) - (A - 1.0) * cw + two_sqrtA_alpha;
    q->b0 = (A * ((A + 1.0) + (A - 1.0) * cw + two_sqrtA_alpha)) / a0;
    q->b1 = (-2.0 * A * ((A - 1.0) + (A + 1.0) * cw)) / a0;
    q->b2 = (A * ((A + 1.0) + (A - 1.0) * cw - two_sqrtA_alpha)) / a0;
    q->a1 = (2.0 * ((A - 1.0) - (A + 1.0) * cw)) / a0;
    q->a2 = ((A + 1.0) - (A - 1.0) * cw - two_sqrtA_alpha) / a0;
}

// Soft-knee single-band envelope compressor (returns linear gain <= 1.0)
typedef struct {
    double env;
    double att_coeff;
    double rel_coeff;
} BandComp;

static void comp_setup(BandComp *c, double fs, double att_ms, double rel_ms) {
    c->att_coeff = exp(-1.0 / (fs * att_ms * 0.001));
    c->rel_coeff = exp(-1.0 / (fs * rel_ms * 0.001));
}

static inline double comp_gain(BandComp *c, double level, double thresh_db, double ratio, double knee_db) {
    if (ratio <= 1.001) return 1.0;
    double coeff = (level > c->env) ? c->att_coeff : c->rel_coeff;
    c->env = coeff * c->env + (1.0 - coeff) * level;
    if (c->env < 1e-6) return 1.0;

    double in_db = 20.0 * log10(c->env);
    double over = in_db - thresh_db;
    double half_knee = 0.5 * knee_db;
    double gr_db = 0.0;
    if (over <= -half_knee) {
        gr_db = 0.0;
    } else if (over < half_knee) {
        double x = over + half_knee;
        gr_db = ((1.0 / ratio) - 1.0) * (x * x) / (2.0 * knee_db);
    } else {
        gr_db = ((1.0 / ratio) - 1.0) * over;
    }
    return pow(10.0, gr_db / 20.0);
}

typedef struct {
    OpdBiquadCoeffs left[OPD_MAX_BIQUADS_PER_CH];
    OpdBiquadCoeffs right[OPD_MAX_BIQUADS_PER_CH];
    int left_count;
    int right_count;
} OpdBankStaging;

typedef struct {
    Biquad left[OPD_MAX_BIQUADS_PER_CH];
    Biquad right[OPD_MAX_BIQUADS_PER_CH];
    int left_count;
    int right_count;
} OpdBankRuntime;

// Global DSP state (single real-time audio consumer thread, atomic/seqlock updates from UI thread)
typedef struct {
    double fs;

    // Runtime-loaded speaker calibration banks (seqlock-staged -> audio-thread private copies)
    _Atomic uint32_t bank_seq; // even = consistent, odd = UI update in progress
    OpdBankStaging staged_banks[OPD_BANK_COUNT];
    uint32_t active_bank_seq;
    OpdBankRuntime active_banks[OPD_BANK_COUNT];
    _Atomic int has_calibration;

    // Gentle musical polish filters (body @ 215 Hz, air shelf @ 10.5 kHz)
    Biquad body_l, body_r;
    Biquad air_l, air_r;

    // Psychoacoustic Virtual Bass (PowerBass-inspired)
    Biquad pb_in_hpf, pb_in_lpf;     // extract 52..155 Hz fundamental
    Biquad pb_out_hpf, pb_out_lpf;   // isolate 145..360 Hz clean harmonics

    // 2-band Linkwitz-Riley (300 Hz) split for gentle multiband dynamics
    Biquad xover_lo_l1, xover_lo_l2, xover_lo_r1, xover_lo_r2;
    Biquad xover_hi_l1, xover_hi_l2, xover_hi_r1, xover_hi_r2;

    // Band compressors + final safety peak limiter
    BandComp comp_lo;
    BandComp comp_hi;
    double lim_env;
    double lim_att, lim_rel;

    // Smooth bypass crossfade (1.0 = wet, 0.0 = dry)
    double wet_mix;

    // Active runtime cached config
    int cur_preset;
    int cur_comp;
    int cur_bass;

    // Atomic parameters set from UI thread
    _Atomic uint32_t packed_params;

    // Live meters (updated once per block)
    _Atomic float meter_in_db;
    _Atomic float meter_out_db;
    _Atomic float meter_gr_db;
    _Atomic uint64_t frames_total;
    _Atomic uint64_t cb_total;
} OpdDspState;

static OpdDspState g_dsp;

static inline uint32_t pack_params(OpdDspParams p) {
    return ((uint32_t)(p.preset & 0xFF)) |
           (((uint32_t)(p.comp_level & 0xFF)) << 8) |
           (((uint32_t)(p.bass_level & 0xFF)) << 16) |
           (((uint32_t)(p.bypass ? 1 : 0)) << 24);
}

static inline OpdDspParams unpack_params(uint32_t v) {
    OpdDspParams p;
    p.preset     = (int)(v & 0xFF);
    p.comp_level = (int)((v >> 8) & 0xFF);
    p.bass_level = (int)((v >> 16) & 0xFF);
    p.bypass     = (int)((v >> 24) & 0xFF);
    return p;
}

bool opd_dsp_is_biquad_stable(const OpdBiquadCoeffs *c) {
    if (!c) return false;
    if (!isfinite(c->b0) || !isfinite(c->b1) || !isfinite(c->b2) ||
        !isfinite(c->a1) || !isfinite(c->a2)) {
        return false;
    }
    // Jury / Schur stability criterion for 2nd-order denominator 1 + a1*z^-1 + a2*z^-2
    if (fabs(c->a2) >= 1.0 - 1e-9) return false;
    if (fabs(c->a1) >= (1.0 + c->a2) - 1e-9) return false;
    return true;
}

static void sync_banks_from_staging_if_needed(void) {
    uint32_t seq1 = atomic_load_explicit(&g_dsp.bank_seq, memory_order_acquire);
    if ((seq1 & 1u) != 0u || seq1 == g_dsp.active_bank_seq) {
        return;
    }
    OpdBankStaging snap[OPD_BANK_COUNT];
    memcpy(snap, g_dsp.staged_banks, sizeof(snap));
    atomic_thread_fence(memory_order_acquire);
    uint32_t seq2 = atomic_load_explicit(&g_dsp.bank_seq, memory_order_acquire);
    if (seq1 != seq2) {
        return; // Writer updated concurrently; retry on next audio block
    }

    for (int b = 0; b < OPD_BANK_COUNT; b++) {
        int lc = snap[b].left_count;
        int rc = snap[b].right_count;
        if (lc < 0) lc = 0;
        if (lc > OPD_MAX_BIQUADS_PER_CH) lc = OPD_MAX_BIQUADS_PER_CH;
        if (rc < 0) rc = 0;
        if (rc > OPD_MAX_BIQUADS_PER_CH) rc = OPD_MAX_BIQUADS_PER_CH;
        g_dsp.active_banks[b].left_count = lc;
        g_dsp.active_banks[b].right_count = rc;
        for (int i = 0; i < lc; i++) {
            bq_set_raw(&g_dsp.active_banks[b].left[i], &snap[b].left[i]);
            bq_reset(&g_dsp.active_banks[b].left[i]);
        }
        for (int i = 0; i < rc; i++) {
            bq_set_raw(&g_dsp.active_banks[b].right[i], &snap[b].right[i]);
            bq_reset(&g_dsp.active_banks[b].right[i]);
        }
    }
    g_dsp.active_bank_seq = seq1;
}

bool opd_dsp_set_filter_bank(int bank_id,
                             const OpdBiquadCoeffs *left, int left_count,
                             const OpdBiquadCoeffs *right, int right_count) {
    if (bank_id < 0 || bank_id >= OPD_BANK_COUNT) return false;
    if (left_count < 0 || left_count > OPD_MAX_BIQUADS_PER_CH) return false;
    if (right_count < 0 || right_count > OPD_MAX_BIQUADS_PER_CH) return false;
    if (left_count > 0 && !left) return false;
    if (right_count > 0 && !right) return false;

    for (int i = 0; i < left_count; i++) {
        if (!opd_dsp_is_biquad_stable(&left[i])) return false;
    }
    for (int i = 0; i < right_count; i++) {
        if (!opd_dsp_is_biquad_stable(&right[i])) return false;
    }

    uint32_t seq = atomic_load_explicit(&g_dsp.bank_seq, memory_order_relaxed);
    atomic_store_explicit(&g_dsp.bank_seq, seq + 1u, memory_order_release); // odd: write begin

    g_dsp.staged_banks[bank_id].left_count = left_count;
    g_dsp.staged_banks[bank_id].right_count = right_count;
    if (left_count > 0) {
        memcpy(g_dsp.staged_banks[bank_id].left, left, (size_t)left_count * sizeof(OpdBiquadCoeffs));
    }
    if (right_count > 0) {
        memcpy(g_dsp.staged_banks[bank_id].right, right, (size_t)right_count * sizeof(OpdBiquadCoeffs));
    }

    int any_loaded = 0;
    for (int b = 0; b < OPD_BANK_COUNT; b++) {
        if (g_dsp.staged_banks[b].left_count > 0 || g_dsp.staged_banks[b].right_count > 0) {
            any_loaded = 1;
            break;
        }
    }
    atomic_store_explicit(&g_dsp.has_calibration, any_loaded, memory_order_release);
    atomic_store_explicit(&g_dsp.bank_seq, seq + 2u, memory_order_release); // even: write commit
    return true;
}

void opd_dsp_clear_filter_banks(void) {
    uint32_t seq = atomic_load_explicit(&g_dsp.bank_seq, memory_order_relaxed);
    atomic_store_explicit(&g_dsp.bank_seq, seq + 1u, memory_order_release);
    memset(g_dsp.staged_banks, 0, sizeof(g_dsp.staged_banks));
    atomic_store_explicit(&g_dsp.has_calibration, 0, memory_order_release);
    atomic_store_explicit(&g_dsp.bank_seq, seq + 2u, memory_order_release);
}

bool opd_dsp_has_calibration(void) {
    return atomic_load_explicit(&g_dsp.has_calibration, memory_order_acquire) != 0;
}

int opd_dsp_get_bank_stage_count(int bank_id, int channel) {
    if (bank_id < 0 || bank_id >= OPD_BANK_COUNT) return 0;
    if (channel != 0 && channel != 1) return 0;
    uint32_t seq1, seq2;
    int count = 0;
    do {
        seq1 = atomic_load_explicit(&g_dsp.bank_seq, memory_order_acquire);
        if ((seq1 & 1u) != 0u) continue;
        count = (channel == 0) ? g_dsp.staged_banks[bank_id].left_count
                               : g_dsp.staged_banks[bank_id].right_count;
        atomic_thread_fence(memory_order_acquire);
        seq2 = atomic_load_explicit(&g_dsp.bank_seq, memory_order_acquire);
    } while (seq1 != seq2);
    return count;
}

static void update_polish_filters(int preset, int bass_level) {
    double fs = g_dsp.fs > 8000.0 ? g_dsp.fs : 48000.0;
    double body_db = 0.0;
    if (bass_level == OPD_BASS_GENTLE) body_db = 0.8;
    else if (bass_level == OPD_BASS_MEDIUM) body_db = 1.6;
    else if (bass_level == OPD_BASS_STRONG) body_db = 2.6;
    if (preset == OPD_PRESET_VOCAL_CLEAR) body_db *= 0.4;

    double air_db = (preset == OPD_PRESET_VOCAL_CLEAR) ? 1.0 : 1.8;

    bq_design_peaking(&g_dsp.body_l, fs, 215.0, 0.80, body_db);
    bq_design_peaking(&g_dsp.body_r, fs, 215.0, 0.80, body_db);
    bq_design_highshelf(&g_dsp.air_l, fs, 10500.0, 0.70, air_db);
    bq_design_highshelf(&g_dsp.air_r, fs, 10500.0, 0.70, air_db);
}

void opd_dsp_reset(void) {
    for (int b = 0; b < OPD_BANK_COUNT; b++) {
        for (int i = 0; i < OPD_MAX_BIQUADS_PER_CH; i++) {
            bq_reset(&g_dsp.active_banks[b].left[i]);
            bq_reset(&g_dsp.active_banks[b].right[i]);
        }
    }
    bq_reset(&g_dsp.body_l); bq_reset(&g_dsp.body_r);
    bq_reset(&g_dsp.air_l);  bq_reset(&g_dsp.air_r);
    bq_reset(&g_dsp.pb_in_hpf);  bq_reset(&g_dsp.pb_in_lpf);
    bq_reset(&g_dsp.pb_out_hpf); bq_reset(&g_dsp.pb_out_lpf);
    bq_reset(&g_dsp.xover_lo_l1); bq_reset(&g_dsp.xover_lo_l2);
    bq_reset(&g_dsp.xover_lo_r1); bq_reset(&g_dsp.xover_lo_r2);
    bq_reset(&g_dsp.xover_hi_l1); bq_reset(&g_dsp.xover_hi_l2);
    bq_reset(&g_dsp.xover_hi_r1); bq_reset(&g_dsp.xover_hi_r2);
    g_dsp.comp_lo.env = 0.0;
    g_dsp.comp_hi.env = 0.0;
    g_dsp.lim_env = 0.0;
}

void opd_dsp_init(double sample_rate) {
    // Preserve any already-loaded runtime calibration banks across sample-rate re-init
    OpdBankStaging saved_banks[OPD_BANK_COUNT];
    int saved_has_cal = atomic_load_explicit(&g_dsp.has_calibration, memory_order_acquire);
    memcpy(saved_banks, g_dsp.staged_banks, sizeof(saved_banks));

    memset(&g_dsp, 0, sizeof(g_dsp));
    double fs = (sample_rate > 8000.0) ? sample_rate : 48000.0;
    g_dsp.fs = fs;

    memcpy(g_dsp.staged_banks, saved_banks, sizeof(saved_banks));
    atomic_store_explicit(&g_dsp.has_calibration, saved_has_cal, memory_order_release);
    atomic_store_explicit(&g_dsp.bank_seq, 2u, memory_order_release);
    g_dsp.active_bank_seq = 0u;
    sync_banks_from_staging_if_needed();

    // PowerBass psychoacoustic harmonic generator filters
    bq_design_hpf(&g_dsp.pb_in_hpf,  fs,  52.0, 0.7071);
    bq_design_lpf(&g_dsp.pb_in_lpf,  fs, 155.0, 0.7071);
    bq_design_hpf(&g_dsp.pb_out_hpf, fs, 145.0, 0.7071);
    bq_design_lpf(&g_dsp.pb_out_lpf, fs, 360.0, 0.7071);

    // 4th-order Linkwitz-Riley crossover at 300 Hz (two cascaded Butterworth Q=0.7071)
    bq_design_lpf(&g_dsp.xover_lo_l1, fs, 300.0, 0.7071);
    bq_design_lpf(&g_dsp.xover_lo_l2, fs, 300.0, 0.7071);
    bq_design_lpf(&g_dsp.xover_lo_r1, fs, 300.0, 0.7071);
    bq_design_lpf(&g_dsp.xover_lo_r2, fs, 300.0, 0.7071);
    bq_design_hpf(&g_dsp.xover_hi_l1, fs, 300.0, 0.7071);
    bq_design_hpf(&g_dsp.xover_hi_l2, fs, 300.0, 0.7071);
    bq_design_hpf(&g_dsp.xover_hi_r1, fs, 300.0, 0.7071);
    bq_design_hpf(&g_dsp.xover_hi_r2, fs, 300.0, 0.7071);

    // Gentle musical compressor time constants (preserve drum & vocal transients)
    comp_setup(&g_dsp.comp_lo, fs, 12.0, 130.0);
    comp_setup(&g_dsp.comp_hi, fs, 18.0, 160.0);

    // Transparent peak safety limiter (fast 0.4ms attack, smooth 65ms release)
    g_dsp.lim_att = exp(-1.0 / (fs * 0.0004));
    g_dsp.lim_rel = exp(-1.0 / (fs * 0.065));

    OpdDspParams def = {
        .preset = OPD_PRESET_NATURAL_MUSIC,
        .comp_level = OPD_COMP_LIGHT,
        .bass_level = OPD_BASS_MEDIUM,
        .bypass = 0
    };
    g_dsp.cur_preset = def.preset;
    g_dsp.cur_comp   = def.comp_level;
    g_dsp.cur_bass   = def.bass_level;
    g_dsp.wet_mix    = 1.0;
    update_polish_filters(def.preset, def.bass_level);
    atomic_store_explicit(&g_dsp.packed_params, pack_params(def), memory_order_release);
    atomic_store_explicit(&g_dsp.meter_in_db, -96.0f, memory_order_relaxed);
    atomic_store_explicit(&g_dsp.meter_out_db, -96.0f, memory_order_relaxed);
    atomic_store_explicit(&g_dsp.meter_gr_db, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&g_dsp.frames_total, 0, memory_order_relaxed);
    atomic_store_explicit(&g_dsp.cb_total, 0, memory_order_relaxed);
}

void opd_dsp_set_params(OpdDspParams params) {
    atomic_store_explicit(&g_dsp.packed_params, pack_params(params), memory_order_release);
}

OpdDspParams opd_dsp_get_params(void) {
    return unpack_params(atomic_load_explicit(&g_dsp.packed_params, memory_order_acquire));
}

void opd_dsp_get_meters(OpdDspMeters *out_meters) {
    if (!out_meters) return;
    out_meters->input_rms_db      = atomic_load_explicit(&g_dsp.meter_in_db, memory_order_relaxed);
    out_meters->output_rms_db     = atomic_load_explicit(&g_dsp.meter_out_db, memory_order_relaxed);
    out_meters->gain_reduction_db = atomic_load_explicit(&g_dsp.meter_gr_db, memory_order_relaxed);
    out_meters->frames_processed  = atomic_load_explicit(&g_dsp.frames_total, memory_order_relaxed);
    out_meters->callbacks_count   = atomic_load_explicit(&g_dsp.cb_total, memory_order_relaxed);
}

static inline double soft_ceiling(double x, double knee_start, double limit) {
    double ax = fabs(x);
    if (ax <= knee_start) return x;
    double span = limit - knee_start;
    double excess = (ax - knee_start) / span;
    double y = knee_start + span * tanh(excess);
    return (x >= 0.0) ? y : -y;
}

static void process_core(const float *in_l, const float *in_r, int in_stride,
                         float *out_l, float *out_r, int out_stride, uint32_t n) {
    sync_banks_from_staging_if_needed();

    OpdDspParams p = unpack_params(atomic_load_explicit(&g_dsp.packed_params, memory_order_acquire));
    if (p.preset != g_dsp.cur_preset || p.bass_level != g_dsp.cur_bass) {
        g_dsp.cur_preset = p.preset;
        g_dsp.cur_bass   = p.bass_level;
        update_polish_filters(p.preset, p.bass_level);
    }
    g_dsp.cur_comp = p.comp_level;

    int bank_idx = (p.preset == OPD_PRESET_VOCAL_CLEAR) ? OPD_BANK_VOCAL : OPD_BANK_MEDIA;
    OpdBankRuntime *bank = &g_dsp.active_banks[bank_idx];
    // Fall back to media bank if vocal bank wasn't loaded separately
    if (bank_idx == OPD_BANK_VOCAL && bank->left_count == 0 && bank->right_count == 0) {
        bank = &g_dsp.active_banks[OPD_BANK_MEDIA];
    }
    bool bank_active = (bank->left_count > 0 || bank->right_count > 0);

    // Harmonic virtual bass mix
    double pb_mix = 0.0;
    if (p.bass_level == OPD_BASS_GENTLE)      pb_mix = 0.14;
    else if (p.bass_level == OPD_BASS_MEDIUM) pb_mix = 0.24;
    else if (p.bass_level == OPD_BASS_STRONG) pb_mix = 0.36;
    if (p.preset == OPD_PRESET_VOCAL_CLEAR)   pb_mix *= 0.35;

    // Gentle dynamics settings (avoid heavy OEM over-compression).
    // Only apply notch-compensation makeup gain when a speaker calibration bank is loaded.
    double lo_thr = -14.0, lo_rat = 1.70, hi_thr = -11.0, hi_rat = 1.35;
    double makeup_db = 0.0;
    if (p.comp_level == OPD_COMP_OFF) {
        lo_rat = 1.0; hi_rat = 1.0;
        makeup_db = bank_active ? 2.4 : 0.0;
    } else if (p.comp_level == OPD_COMP_LIGHT) {
        lo_thr = -14.0; lo_rat = 1.70;
        hi_thr = -11.0; hi_rat = 1.35;
        makeup_db = bank_active ? 3.5 : 0.8;
    } else { // OPD_COMP_FULL
        lo_thr = -16.5; lo_rat = 2.30;
        hi_thr = -15.0; hi_rat = 2.00;
        makeup_db = bank_active ? 5.2 : 2.0;
    }
    if (bank_active && p.preset == OPD_PRESET_VOCAL_CLEAR) {
        makeup_db += 0.5;
    }
    double makeup_lin = pow(10.0, makeup_db / 20.0);
    double hi_width = (p.preset == OPD_PRESET_CINEMA_FULL) ? 1.16 : 1.04;

    double target_wet = p.bypass ? 0.0 : 1.0;
    double wet_step = 1.0 / (g_dsp.fs * 0.015); // 15 ms click-free crossfade

    double sum_in_sq = 0.0, sum_out_sq = 0.0;
    double min_gr_lin = 1.0;

    for (uint32_t i = 0; i < n; i++) {
        double dry_l = (double)in_l[i * in_stride];
        double dry_r = (double)in_r[i * in_stride];
        if (!isfinite(dry_l)) dry_l = 0.0;
        if (!isfinite(dry_r)) dry_r = 0.0;
        sum_in_sq += 0.5 * (dry_l * dry_l + dry_r * dry_r);

        // Smooth wet/dry crossfade
        if (g_dsp.wet_mix < target_wet) {
            g_dsp.wet_mix += wet_step;
            if (g_dsp.wet_mix > target_wet) g_dsp.wet_mix = target_wet;
        } else if (g_dsp.wet_mix > target_wet) {
            g_dsp.wet_mix -= wet_step;
            if (g_dsp.wet_mix < target_wet) g_dsp.wet_mix = target_wet;
        }

        // Stage 1: Psychoacoustic virtual bass (extracted pre-HPF so sub-bass generates audible 145-360 Hz harmonics)
        double harm = 0.0;
        if (pb_mix > 0.001) {
            double mono_in = 0.5 * (dry_l + dry_r);
            double sub = bq_tick(&g_dsp.pb_in_lpf, bq_tick(&g_dsp.pb_in_hpf, mono_in));
            double driven = sub * 2.2;
            double sq = 0.35 * driven * driven;
            double gen = tanh(driven + sq) - tanh(sq);
            harm = bq_tick(&g_dsp.pb_out_lpf, bq_tick(&g_dsp.pb_out_hpf, gen)) * pb_mix;
        }

        double xl = dry_l + harm;
        double xr = dry_r + harm;

        // Stage 2: User-extracted speaker acoustic calibration biquad bank (unity passthrough if unloaded)
        for (int k = 0; k < bank->left_count; k++)  xl = bq_tick(&bank->left[k], xl);
        for (int k = 0; k < bank->right_count; k++) xr = bq_tick(&bank->right[k], xr);

        // Stage 3: Musical polish (215 Hz body + 10.5 kHz air, applied only when calibrated or bass active)
        if (bank_active) {
            xl = bq_tick(&g_dsp.air_l, bq_tick(&g_dsp.body_l, xl));
            xr = bq_tick(&g_dsp.air_r, bq_tick(&g_dsp.body_r, xr));
        }

        // Stage 4: 2-band Linkwitz-Riley (300 Hz) gentle dynamics + subtle high-band width
        double lo_l = bq_tick(&g_dsp.xover_lo_l2, bq_tick(&g_dsp.xover_lo_l1, xl));
        double lo_r = bq_tick(&g_dsp.xover_lo_r2, bq_tick(&g_dsp.xover_lo_r1, xr));
        double hi_l = bq_tick(&g_dsp.xover_hi_l2, bq_tick(&g_dsp.xover_hi_l1, xl));
        double hi_r = bq_tick(&g_dsp.xover_hi_r2, bq_tick(&g_dsp.xover_hi_r1, xr));

        double lo_lvl = fmax(fabs(lo_l), fabs(lo_r));
        double hi_lvl = fmax(fabs(hi_l), fabs(hi_r));
        double g_lo = comp_gain(&g_dsp.comp_lo, lo_lvl, lo_thr, lo_rat, 6.0);
        double g_hi = comp_gain(&g_dsp.comp_hi, hi_lvl, hi_thr, hi_rat, 6.0);
        double min_band = fmin(g_lo, g_hi);
        if (min_band < min_gr_lin) min_gr_lin = min_band;

        double mid_h  = 0.5 * (hi_l + hi_r);
        double side_h = 0.5 * (hi_l - hi_r) * hi_width;
        hi_l = (mid_h + side_h) * g_hi;
        hi_r = (mid_h - side_h) * g_hi;

        double wet_l = (lo_l * g_lo + hi_l) * makeup_lin;
        double wet_r = (lo_r * g_lo + hi_r) * makeup_lin;

        // Stage 5: Transparent safety peak limiter
        double pk = fmax(fabs(wet_l), fabs(wet_r));
        double lc = (pk > g_dsp.lim_env) ? g_dsp.lim_att : g_dsp.lim_rel;
        g_dsp.lim_env = lc * g_dsp.lim_env + (1.0 - lc) * pk;
        double lim_g = (g_dsp.lim_env > 0.89) ? (0.89 / g_dsp.lim_env) : 1.0;
        if (lim_g < min_gr_lin) min_gr_lin = lim_g;

        wet_l = soft_ceiling(wet_l * lim_g, 0.86, 0.96);
        wet_r = soft_ceiling(wet_r * lim_g, 0.86, 0.96);

        double w = g_dsp.wet_mix;
        double yl = dry_l * (1.0 - w) + wet_l * w;
        double yr = dry_r * (1.0 - w) + wet_r * w;

        sum_out_sq += 0.5 * (yl * yl + yr * yr);
        out_l[i * out_stride] = (float)yl;
        out_r[i * out_stride] = (float)yr;
    }

    if (n > 0) {
        double in_rms  = sqrt(sum_in_sq / (double)n);
        double out_rms = sqrt(sum_out_sq / (double)n);
        float in_db  = (in_rms  > 1e-5) ? (float)(20.0 * log10(in_rms))  : -96.0f;
        float out_db = (out_rms > 1e-5) ? (float)(20.0 * log10(out_rms)) : -96.0f;
        float gr_db  = (min_gr_lin < 0.9999) ? (float)(20.0 * log10(min_gr_lin)) : 0.0f;
        atomic_store_explicit(&g_dsp.meter_in_db, in_db, memory_order_relaxed);
        atomic_store_explicit(&g_dsp.meter_out_db, out_db, memory_order_relaxed);
        atomic_store_explicit(&g_dsp.meter_gr_db, gr_db, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_dsp.frames_total, n, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_dsp.cb_total, 1, memory_order_relaxed);
    }
}

void opd_dsp_process_interleaved_f32(const float *in_lr, float *out_lr, uint32_t frame_count) {
    if (!in_lr || !out_lr || frame_count == 0) return;
    process_core(in_lr, in_lr + 1, 2, out_lr, out_lr + 1, 2, frame_count);
}

void opd_dsp_process_planar_f32(const float *in_l, const float *in_r,
                                float *out_l, float *out_r, uint32_t frame_count) {
    if (!in_l || !in_r || !out_l || !out_r || frame_count == 0) return;
    process_core(in_l, in_r, 1, out_l, out_r, 1, frame_count);
}

// ============================================================================
// Lock-Free SPSC Stereo Float32 Ring Buffer (Tap Input -> Direct Speaker Output)
// ============================================================================

#define OPD_RING_FRAMES 16384u
#define OPD_RING_MASK   (OPD_RING_FRAMES - 1u)

typedef struct {
    float buf[OPD_RING_FRAMES * 2u];
    _Atomic uint64_t write_pos;
    _Atomic uint64_t read_pos;
    _Atomic int primed;
    _Atomic float tap_rms_db;
    _Atomic uint64_t tap_callbacks;
    _Atomic uint64_t out_callbacks;
    _Atomic uint64_t underruns;
    _Atomic uint64_t overruns;
    float last_l;
    float last_r;
} OpdRingState;

static OpdRingState g_ring;

void opd_ring_reset(void) {
    memset(g_ring.buf, 0, sizeof(g_ring.buf));
    atomic_store_explicit(&g_ring.write_pos, 0, memory_order_release);
    atomic_store_explicit(&g_ring.read_pos, 0, memory_order_release);
    atomic_store_explicit(&g_ring.primed, 0, memory_order_release);
    atomic_store_explicit(&g_ring.tap_rms_db, -96.0f, memory_order_relaxed);
    atomic_store_explicit(&g_ring.tap_callbacks, 0, memory_order_relaxed);
    atomic_store_explicit(&g_ring.out_callbacks, 0, memory_order_relaxed);
    atomic_store_explicit(&g_ring.underruns, 0, memory_order_relaxed);
    atomic_store_explicit(&g_ring.overruns, 0, memory_order_relaxed);
    g_ring.last_l = 0.0f;
    g_ring.last_r = 0.0f;
}

void opd_ring_push_interleaved_f32(const float *in_lr, uint32_t frame_count) {
    atomic_fetch_add_explicit(&g_ring.tap_callbacks, 1, memory_order_relaxed);
    if (!in_lr || frame_count == 0) return;

    double sum_sq = 0.0;
    for (uint32_t i = 0; i < frame_count; i++) {
        double l = (double)in_lr[2u * i];
        double r = (double)in_lr[2u * i + 1u];
        sum_sq += 0.5 * (l * l + r * r);
    }
    double rms = sqrt(sum_sq / (double)frame_count);
    float rms_db = (rms > 1e-5) ? (float)(20.0 * log10(rms)) : -96.0f;
    atomic_store_explicit(&g_ring.tap_rms_db, rms_db, memory_order_relaxed);

    uint64_t w = atomic_load_explicit(&g_ring.write_pos, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&g_ring.read_pos, memory_order_acquire);
    uint64_t avail = (w >= r) ? (w - r) : 0;
    if (avail + (uint64_t)frame_count > (uint64_t)OPD_RING_FRAMES) {
        atomic_fetch_add_explicit(&g_ring.overruns, 1, memory_order_relaxed);
        return;
    }

    uint32_t idx = (uint32_t)(w & OPD_RING_MASK);
    uint32_t first = OPD_RING_FRAMES - idx;
    if (first > frame_count) first = frame_count;
    memcpy(&g_ring.buf[idx * 2u], in_lr, (size_t)first * 2u * sizeof(float));
    uint32_t rem = frame_count - first;
    if (rem > 0) {
        memcpy(&g_ring.buf[0], &in_lr[first * 2u], (size_t)rem * 2u * sizeof(float));
    }

    atomic_store_explicit(&g_ring.write_pos, w + (uint64_t)frame_count, memory_order_release);
}

void opd_ring_push_planar_f32(const float *in_l, const float *in_r, uint32_t frame_count) {
    atomic_fetch_add_explicit(&g_ring.tap_callbacks, 1, memory_order_relaxed);
    if (!in_l || !in_r || frame_count == 0) return;

    double sum_sq = 0.0;
    for (uint32_t i = 0; i < frame_count; i++) {
        double l = (double)in_l[i];
        double r = (double)in_r[i];
        sum_sq += 0.5 * (l * l + r * r);
    }
    double rms = sqrt(sum_sq / (double)frame_count);
    float rms_db = (rms > 1e-5) ? (float)(20.0 * log10(rms)) : -96.0f;
    atomic_store_explicit(&g_ring.tap_rms_db, rms_db, memory_order_relaxed);

    uint64_t w = atomic_load_explicit(&g_ring.write_pos, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&g_ring.read_pos, memory_order_acquire);
    uint64_t avail = (w >= r) ? (w - r) : 0;
    if (avail + (uint64_t)frame_count > (uint64_t)OPD_RING_FRAMES) {
        atomic_fetch_add_explicit(&g_ring.overruns, 1, memory_order_relaxed);
        return;
    }

    for (uint32_t i = 0; i < frame_count; i++) {
        uint32_t pos = (uint32_t)((w + i) & OPD_RING_MASK) * 2u;
        g_ring.buf[pos]      = in_l[i];
        g_ring.buf[pos + 1u] = in_r[i];
    }

    atomic_store_explicit(&g_ring.write_pos, w + (uint64_t)frame_count, memory_order_release);
}

static bool ring_pop_raw_interleaved(float *dst_lr, uint32_t frame_count) {
    atomic_fetch_add_explicit(&g_ring.out_callbacks, 1, memory_order_relaxed);
    if (!dst_lr || frame_count == 0) return false;

    uint64_t r = atomic_load_explicit(&g_ring.read_pos, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&g_ring.write_pos, memory_order_acquire);
    uint64_t avail = (w >= r) ? (w - r) : 0;

    // Trim excessive latency buildup (> 2560 frames ~= 53 ms) back to a clean cushion
    uint64_t max_lat = (uint64_t)frame_count * 5u;
    if (max_lat < 2560u) max_lat = 2560u;
    if (avail > max_lat) {
        uint64_t keep = (uint64_t)frame_count + 256u;
        r = w - keep;
        avail = keep;
        atomic_fetch_add_explicit(&g_ring.overruns, 1, memory_order_relaxed);
    }

    int is_primed = atomic_load_explicit(&g_ring.primed, memory_order_relaxed);
    if (!is_primed) {
        uint64_t need = (uint64_t)frame_count + 256u;
        if (avail < need) {
            memset(dst_lr, 0, (size_t)frame_count * 2u * sizeof(float));
            atomic_store_explicit(&g_ring.read_pos, r, memory_order_release);
            return false;
        }
        atomic_store_explicit(&g_ring.primed, 1, memory_order_relaxed);
    }

    if (avail < (uint64_t)frame_count) {
        uint32_t have = (uint32_t)avail;
        if (have > 0) {
            uint32_t idx = (uint32_t)(r & OPD_RING_MASK);
            uint32_t first = OPD_RING_FRAMES - idx;
            if (first > have) first = have;
            memcpy(dst_lr, &g_ring.buf[idx * 2u], (size_t)first * 2u * sizeof(float));
            uint32_t rem = have - first;
            if (rem > 0) {
                memcpy(&dst_lr[first * 2u], &g_ring.buf[0], (size_t)rem * 2u * sizeof(float));
            }
            g_ring.last_l = dst_lr[(have - 1u) * 2u];
            g_ring.last_r = dst_lr[(have - 1u) * 2u + 1u];
        }
        uint32_t miss = frame_count - have;
        uint32_t fade = (miss < 32u) ? miss : 32u;
        for (uint32_t i = 0; i < miss; i++) {
            float g = (i < fade) ? (1.0f - (float)(i + 1u) / (float)fade) : 0.0f;
            dst_lr[(have + i) * 2u]      = g_ring.last_l * g;
            dst_lr[(have + i) * 2u + 1u] = g_ring.last_r * g;
        }
        g_ring.last_l = 0.0f;
        g_ring.last_r = 0.0f;
        atomic_store_explicit(&g_ring.read_pos, r + (uint64_t)have, memory_order_release);
        atomic_store_explicit(&g_ring.primed, 0, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_ring.underruns, 1, memory_order_relaxed);
        return true;
    }

    uint32_t idx = (uint32_t)(r & OPD_RING_MASK);
    uint32_t first = OPD_RING_FRAMES - idx;
    if (first > frame_count) first = frame_count;
    memcpy(dst_lr, &g_ring.buf[idx * 2u], (size_t)first * 2u * sizeof(float));
    uint32_t rem = frame_count - first;
    if (rem > 0) {
        memcpy(&dst_lr[first * 2u], &g_ring.buf[0], (size_t)rem * 2u * sizeof(float));
    }
    g_ring.last_l = dst_lr[(frame_count - 1u) * 2u];
    g_ring.last_r = dst_lr[(frame_count - 1u) * 2u + 1u];
    atomic_store_explicit(&g_ring.read_pos, r + (uint64_t)frame_count, memory_order_release);
    return true;
}

void opd_ring_pop_and_process_interleaved_f32(float *out_lr, uint32_t frame_count) {
    if (!out_lr || frame_count == 0) return;
    ring_pop_raw_interleaved(out_lr, frame_count);
    opd_dsp_process_interleaved_f32(out_lr, out_lr, frame_count);
}

void opd_ring_pop_and_process_planar_f32(float *out_l, float *out_r, uint32_t frame_count) {
    if (!out_l || !out_r || frame_count == 0) return;
    float tmp[1024u * 2u];
    uint32_t off = 0;
    while (off < frame_count) {
        uint32_t n = frame_count - off;
        if (n > 1024u) n = 1024u;
        ring_pop_raw_interleaved(tmp, n);
        opd_dsp_process_interleaved_f32(tmp, tmp, n);
        for (uint32_t i = 0; i < n; i++) {
            out_l[off + i] = tmp[i * 2u];
            out_r[off + i] = tmp[i * 2u + 1u];
        }
        off += n;
    }
}

void opd_ring_get_stats(OpdRingStats *out_stats) {
    if (!out_stats) return;
    uint64_t w = atomic_load_explicit(&g_ring.write_pos, memory_order_acquire);
    uint64_t r = atomic_load_explicit(&g_ring.read_pos, memory_order_acquire);
    out_stats->tap_rms_db    = atomic_load_explicit(&g_ring.tap_rms_db, memory_order_relaxed);
    out_stats->tap_callbacks = atomic_load_explicit(&g_ring.tap_callbacks, memory_order_relaxed);
    out_stats->out_callbacks = atomic_load_explicit(&g_ring.out_callbacks, memory_order_relaxed);
    out_stats->fill_frames   = (w >= r) ? (w - r) : 0;
    out_stats->underruns     = atomic_load_explicit(&g_ring.underruns, memory_order_relaxed);
    out_stats->overruns      = atomic_load_explicit(&g_ring.overruns, memory_order_relaxed);
}
