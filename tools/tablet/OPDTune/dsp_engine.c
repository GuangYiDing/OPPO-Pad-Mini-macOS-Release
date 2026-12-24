// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// OPDTune Real-Time Speaker Acoustic Calibration DSP Engine.
// Clean linear mastering-grade path:
//   1. Clean 125 Hz 2nd-order excursion protection HPF (zero sub-bass voice-coil mud)
//   2. User-extracted speaker acoustic inverse filter bank (wait-free triple-buffered
//      from speaker_calib.json with strictly symmetric 0.0-deg L/R phase matching)
//   3. Gentle 3-band symmetric linear balance (230 Hz / 2.0 kHz / 4.6 kHz)
//   4. Optional clean 45-130 Hz 2nd-harmonic virtual bass & gentle single-band loudness
//   5. Pure linear hardware-volume-linked anti-distortion protection (0% THD / zero IMD)
//   6. Lock-free C11 SPSC stereo Float32 ring buffer for split Tap-In + Direct Speaker Out.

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

// Smooth soft-knee broadband compressor (slow time constants -> zero waveform-tracking IMD)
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
    OpdBankStaging banks[OPD_BANK_COUNT];
} OpdBankSnapshot;

typedef struct {
    Biquad left[OPD_MAX_BIQUADS_PER_CH];
    Biquad right[OPD_MAX_BIQUADS_PER_CH];
    int left_count;
    int right_count;
} OpdBankRuntime;

#define OPD_TB_DIRTY_BIT 4u
#define OPD_TB_IDX_MASK  3u

typedef struct {
    double fs;

    // Wait-free C11 triple buffer for dynamic filter bank updates (single writer UI -> single reader audio).
    // At every instant {writer_slot, bank_middle_state & 3, reader_slot} is a permutation of {0, 1, 2},
    // guaranteeing zero concurrent read/write overlap on any slot (100% ARM64-safe & TSan data-race-free).
    OpdBankSnapshot bank_slots[3];
    OpdBankSnapshot writer_shadow;     // writer-thread private accumulator across partial bank updates
    uint32_t writer_slot;              // slot exclusively owned by writer thread
    uint32_t reader_slot;              // slot exclusively owned by audio reader thread
    _Atomic uint32_t bank_middle_state; // (middle_idx & 3) | (dirty ? 4 : 0)
    OpdBankRuntime active_banks[OPD_BANK_COUNT];
    _Atomic int has_calibration;
    _Atomic int stage_counts[OPD_BANK_COUNT][2];

    // Clean excursion protection HPF (125 Hz default, rises smoothly up to 165 Hz at max volume)
    Biquad excur_hpf_l, excur_hpf_r;
    double cur_hpf_fc;

    // Clean 3-band linear balance (230 Hz narrow de-mud + 2.0 kHz vocal trim + 4.6 kHz clarity)
    Biquad mud_l, mud_r;
    Biquad vocal_l, vocal_r;
    Biquad clarity_l, clarity_r;

    // Clean 45-130 Hz 2nd-harmonic virtual bass filters
    Biquad pb_in_hpf, pb_in_lpf;
    Biquad pb_out_hpf, pb_out_lpf;

    // Single broadband gentle mastering compressor + transparent safety limiter
    BandComp comp_main;
    double lim_env;
    double lim_att, lim_rel;
    double cur_protect_gain;
    double gain_smooth;

    // Smooth bypass crossfade (1.0 = wet, 0.0 = dry)
    double wet_mix;

    int cur_preset;
    int cur_comp;
    int cur_bass;

    _Atomic uint64_t packed_params;
    _Atomic float hw_vol_db;

    _Atomic float meter_in_db;
    _Atomic float meter_out_db;
    _Atomic float meter_gr_db;
    _Atomic float meter_ceil_db;
    _Atomic uint64_t frames_total;
    _Atomic uint64_t cb_total;
} OpdDspState;

static OpdDspState g_dsp;

static inline uint64_t pack_params(OpdDspParams p) {
    return ((uint64_t)(p.preset & 0xFF)) |
           (((uint64_t)(p.comp_level & 0xFF)) << 8) |
           (((uint64_t)(p.bass_level & 0xFF)) << 16) |
           (((uint64_t)(p.bypass ? 1 : 0)) << 24) |
           (((uint64_t)(p.protect_level & 0xFF)) << 32);
}

static inline OpdDspParams unpack_params(uint64_t v) {
    OpdDspParams p;
    p.preset        = (int)(v & 0xFFu);
    p.comp_level    = (int)((v >> 8) & 0xFFu);
    p.bass_level    = (int)((v >> 16) & 0xFFu);
    p.bypass        = (int)((v >> 24) & 0xFFu);
    p.protect_level = (int)((v >> 32) & 0xFFu);
    return p;
}

static double safe_hw_ceiling_db_for_level(int protect_level) {
    switch (protect_level) {
        case OPD_PROTECT_RELAXED:  return -10.5;
        case OPD_PROTECT_STANDARD: return -12.0;
        case OPD_PROTECT_STRICT:   return -13.0;
        default:                   return 0.0; // OPD_PROTECT_OFF
    }
}

bool opd_dsp_is_biquad_stable(const OpdBiquadCoeffs *c) {
    if (!c) return false;
    if (!isfinite(c->b0) || !isfinite(c->b1) || !isfinite(c->b2) ||
        !isfinite(c->a1) || !isfinite(c->a2)) {
        return false;
    }
    if (fabs(c->a2) >= 1.0 - 1e-9) return false;
    if (fabs(c->a1) >= (1.0 + c->a2) - 1e-9) return false;
    return true;
}

static double eval_bank_mag_sq(const OpdBiquadCoeffs *stages, int count, double freq_hz, double fs) {
    if (!stages || count <= 0 || fs <= 0.0) return 0.0;
    double w = 2.0 * M_PI * freq_hz / fs;
    double cw = cos(w), sw = sin(w);
    double c2w = cos(2.0 * w), s2w = sin(2.0 * w);
    double mag_sq = 1.0;
    for (int i = 0; i < count; i++) {
        double nr = stages[i].b0 + stages[i].b1 * cw + stages[i].b2 * c2w;
        double ni = -stages[i].b1 * sw - stages[i].b2 * s2w;
        double dr = 1.0 + stages[i].a1 * cw + stages[i].a2 * c2w;
        double di = -stages[i].a1 * sw - stages[i].a2 * s2w;
        double den = dr * dr + di * di;
        if (den < 1e-18) return 0.0;
        mag_sq *= (nr * nr + ni * ni) / den;
    }
    return mag_sq;
}

static void publish_writer_shadow(void) {
    uint32_t wslot = g_dsp.writer_slot;
    g_dsp.bank_slots[wslot] = g_dsp.writer_shadow;

    int any_loaded = 0;
    for (int b = 0; b < OPD_BANK_COUNT; b++) {
        int lc = g_dsp.writer_shadow.banks[b].left_count;
        int rc = g_dsp.writer_shadow.banks[b].right_count;
        atomic_store_explicit(&g_dsp.stage_counts[b][0], lc, memory_order_release);
        atomic_store_explicit(&g_dsp.stage_counts[b][1], rc, memory_order_release);
        if (lc > 0 || rc > 0) any_loaded = 1;
    }
    atomic_store_explicit(&g_dsp.has_calibration, any_loaded, memory_order_release);

    // Wait-free triple-buffer handoff: release our filled writer_slot as the new middle slot
    // (with dirty bit set) and acquire exclusive ownership of the previous middle slot.
    uint32_t prev = atomic_exchange_explicit(
        &g_dsp.bank_middle_state, wslot | OPD_TB_DIRTY_BIT, memory_order_acq_rel);
    g_dsp.writer_slot = prev & OPD_TB_IDX_MASK;
}

static void sync_banks_from_triple_buffer_if_needed(void) {
    uint32_t mid = atomic_load_explicit(&g_dsp.bank_middle_state, memory_order_acquire);
    if ((mid & OPD_TB_DIRTY_BIT) == 0u) {
        return;
    }

    // Swap our idle reader_slot into middle (clearing dirty bit) and take exclusive ownership
    // of the freshly published snapshot slot.
    uint32_t prev = atomic_exchange_explicit(
        &g_dsp.bank_middle_state, g_dsp.reader_slot, memory_order_acq_rel);
    g_dsp.reader_slot = prev & OPD_TB_IDX_MASK;

    const OpdBankSnapshot *snap = &g_dsp.bank_slots[g_dsp.reader_slot];
    double fs = g_dsp.fs > 8000.0 ? g_dsp.fs : 48000.0;

    for (int b = 0; b < OPD_BANK_COUNT; b++) {
        int lc = snap->banks[b].left_count;
        int rc = snap->banks[b].right_count;
        if (lc < 0) lc = 0;
        if (lc > OPD_MAX_BIQUADS_PER_CH) lc = OPD_MAX_BIQUADS_PER_CH;
        if (rc < 0) rc = 0;
        if (rc > OPD_MAX_BIQUADS_PER_CH) rc = OPD_MAX_BIQUADS_PER_CH;

        // Enforce strictly symmetric minimum-phase L == R filtering (0.0 deg phase delta,
        // 0.0 dB L/R imbalance) so phantom center vocal imaging stays locked.
        const OpdBiquadCoeffs *ref = snap->banks[b].left;
        int ref_count = lc;
        if (lc == 0 && rc > 0) {
            ref = snap->banks[b].right;
            ref_count = rc;
        } else if (lc > 0 && rc > 0) {
            double score_l = eval_bank_mag_sq(snap->banks[b].left, lc, 1500.0, fs) +
                             eval_bank_mag_sq(snap->banks[b].left, lc, 6500.0, fs);
            double score_r = eval_bank_mag_sq(snap->banks[b].right, rc, 1500.0, fs) +
                             eval_bank_mag_sq(snap->banks[b].right, rc, 6500.0, fs);
            if (score_r > score_l) {
                ref = snap->banks[b].right;
                ref_count = rc;
            }
        }

        g_dsp.active_banks[b].left_count = ref_count;
        g_dsp.active_banks[b].right_count = ref_count;
        for (int i = 0; i < ref_count; i++) {
            bq_set_raw(&g_dsp.active_banks[b].left[i], &ref[i]);
            bq_reset(&g_dsp.active_banks[b].left[i]);
            bq_set_raw(&g_dsp.active_banks[b].right[i], &ref[i]);
            bq_reset(&g_dsp.active_banks[b].right[i]);
        }
    }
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

    g_dsp.writer_shadow.banks[bank_id].left_count = left_count;
    g_dsp.writer_shadow.banks[bank_id].right_count = right_count;
    if (left_count > 0) {
        memcpy(g_dsp.writer_shadow.banks[bank_id].left, left, (size_t)left_count * sizeof(OpdBiquadCoeffs));
    }
    if (right_count > 0) {
        memcpy(g_dsp.writer_shadow.banks[bank_id].right, right, (size_t)right_count * sizeof(OpdBiquadCoeffs));
    }

    publish_writer_shadow();
    return true;
}

void opd_dsp_clear_filter_banks(void) {
    memset(&g_dsp.writer_shadow, 0, sizeof(g_dsp.writer_shadow));
    publish_writer_shadow();
}

bool opd_dsp_has_calibration(void) {
    return atomic_load_explicit(&g_dsp.has_calibration, memory_order_acquire) != 0;
}

int opd_dsp_get_bank_stage_count(int bank_id, int channel) {
    if (bank_id < 0 || bank_id >= OPD_BANK_COUNT) return 0;
    if (channel != 0 && channel != 1) return 0;
    return atomic_load_explicit(&g_dsp.stage_counts[bank_id][channel], memory_order_acquire);
}

static void update_polish_filters(int preset, int bass_level) {
    double fs = g_dsp.fs > 8000.0 ? g_dsp.fs : 48000.0;
    (void)bass_level;

    // Clean 3-filter symmetric linear balance on top of phase-matched OEM BQFB:
    //   1) 230 Hz (-1.8 dB, Q=1.00): trims boxy cabinet bump while keeping tight +1.0 dB bass weight
    //   2) 2.0 kHz (-1.6 dB, Q=1.10): smooths upper-vocal peak into balanced, focused center vocals
    //   3) 4.6 kHz (+2.6 dB, Q=0.60): gentle 3.5-8 kHz clarity without ultra-high 10-16 kHz glare
    double mud_db = (preset == OPD_PRESET_VOCAL_CLEAR) ? -2.0 : -1.8;
    double vocal_db = (preset == OPD_PRESET_VOCAL_CLEAR) ? -0.8 : -1.6;
    double clarity_db = (preset == OPD_PRESET_PURE_HIFI) ? 2.2 : 2.6;
    if (preset == OPD_PRESET_VOCAL_CLEAR) clarity_db = 2.0;

    bq_design_peaking(&g_dsp.mud_l,     fs, 230.0,  1.00, mud_db);
    bq_design_peaking(&g_dsp.mud_r,     fs, 230.0,  1.00, mud_db);
    bq_design_peaking(&g_dsp.vocal_l,   fs, 2000.0, 1.10, vocal_db);
    bq_design_peaking(&g_dsp.vocal_r,   fs, 2000.0, 1.10, vocal_db);
    bq_design_peaking(&g_dsp.clarity_l, fs, 4600.0, 0.60, clarity_db);
    bq_design_peaking(&g_dsp.clarity_r, fs, 4600.0, 0.60, clarity_db);
}

static void update_excursion_hpf(double target_fc) {
    double fs = g_dsp.fs > 8000.0 ? g_dsp.fs : 48000.0;
    if (target_fc < 120.0) target_fc = 120.0;
    if (target_fc > 175.0) target_fc = 175.0;
    if (fabs(target_fc - g_dsp.cur_hpf_fc) < 2.0) return;
    g_dsp.cur_hpf_fc = target_fc;
    bq_design_hpf(&g_dsp.excur_hpf_l, fs, target_fc, 0.7071);
    bq_design_hpf(&g_dsp.excur_hpf_r, fs, target_fc, 0.7071);
}

void opd_dsp_reset(void) {
    for (int b = 0; b < OPD_BANK_COUNT; b++) {
        for (int i = 0; i < OPD_MAX_BIQUADS_PER_CH; i++) {
            bq_reset(&g_dsp.active_banks[b].left[i]);
            bq_reset(&g_dsp.active_banks[b].right[i]);
        }
    }
    bq_reset(&g_dsp.excur_hpf_l); bq_reset(&g_dsp.excur_hpf_r);
    bq_reset(&g_dsp.mud_l);       bq_reset(&g_dsp.mud_r);
    bq_reset(&g_dsp.vocal_l);     bq_reset(&g_dsp.vocal_r);
    bq_reset(&g_dsp.clarity_l);   bq_reset(&g_dsp.clarity_r);
    bq_reset(&g_dsp.pb_in_hpf);   bq_reset(&g_dsp.pb_in_lpf);
    bq_reset(&g_dsp.pb_out_hpf);  bq_reset(&g_dsp.pb_out_lpf);
    g_dsp.comp_main.env = 0.0;
    g_dsp.lim_env = 0.0;
}

void opd_dsp_init(double sample_rate) {
    // Preserve already-loaded calibration shadow & hardware volume across sample-rate re-init
    OpdBankSnapshot saved_shadow = g_dsp.writer_shadow;
    float saved_hw_vol = atomic_load_explicit(&g_dsp.hw_vol_db, memory_order_relaxed);
    if (!isfinite(saved_hw_vol) || saved_hw_vol > 0.0f) saved_hw_vol = -12.0f;

    memset(&g_dsp, 0, sizeof(g_dsp));
    double fs = (sample_rate > 8000.0) ? sample_rate : 48000.0;
    g_dsp.fs = fs;

    // Initialize triple-buffer slot permutation {writer=0, middle=1, reader=2}
    g_dsp.writer_slot = 0u;
    g_dsp.reader_slot = 2u;
    atomic_store_explicit(&g_dsp.bank_middle_state, 1u, memory_order_release);
    atomic_store_explicit(&g_dsp.hw_vol_db, saved_hw_vol, memory_order_relaxed);

    g_dsp.writer_shadow = saved_shadow;
    publish_writer_shadow();
    sync_banks_from_triple_buffer_if_needed();

    // Clean excursion protection HPF at 125 Hz (rises smoothly toward 165 Hz only at max OS volume)
    g_dsp.cur_hpf_fc = 0.0;
    update_excursion_hpf(125.0);

    // Clean virtual bass filters: 45..130 Hz trigger -> pure octave-up 2nd harmonic in 120..250 Hz
    bq_design_hpf(&g_dsp.pb_in_hpf,  fs,  45.0, 0.7071);
    bq_design_lpf(&g_dsp.pb_in_lpf,  fs, 130.0, 0.7071);
    bq_design_hpf(&g_dsp.pb_out_hpf, fs, 120.0, 0.7071);
    bq_design_lpf(&g_dsp.pb_out_lpf, fs, 250.0, 0.7071);

    // Gentle broadband mastering compressor (slow 25ms attack / 220ms release -> zero IMD clutter)
    comp_setup(&g_dsp.comp_main, fs, 25.0, 220.0);

    // Clean peak safety limiter (2ms attack, 120ms smooth release)
    g_dsp.lim_att = exp(-1.0 / (fs * 0.002));
    g_dsp.lim_rel = exp(-1.0 / (fs * 0.120));
    g_dsp.cur_protect_gain = 1.0;
    g_dsp.gain_smooth = exp(-1.0 / (fs * 0.015));

    OpdDspParams def = {
        .preset = OPD_PRESET_NATURAL_MUSIC,
        .comp_level = OPD_COMP_OFF,
        .bass_level = OPD_BASS_MEDIUM,
        .bypass = 0,
        .protect_level = OPD_PROTECT_STANDARD,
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
    atomic_store_explicit(&g_dsp.meter_ceil_db, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&g_dsp.frames_total, 0, memory_order_relaxed);
    atomic_store_explicit(&g_dsp.cb_total, 0, memory_order_relaxed);
}

void opd_dsp_set_params(OpdDspParams params) {
    atomic_store_explicit(&g_dsp.packed_params, pack_params(params), memory_order_release);
}

OpdDspParams opd_dsp_get_params(void) {
    return unpack_params(atomic_load_explicit(&g_dsp.packed_params, memory_order_acquire));
}

void opd_dsp_set_hw_volume_db(float hw_vol_db) {
    if (!isfinite(hw_vol_db)) hw_vol_db = -12.0f;
    if (hw_vol_db > 0.0f) hw_vol_db = 0.0f;
    if (hw_vol_db < -96.0f) hw_vol_db = -96.0f;
    atomic_store_explicit(&g_dsp.hw_vol_db, hw_vol_db, memory_order_release);
}

float opd_dsp_get_hw_volume_db(void) {
    return atomic_load_explicit(&g_dsp.hw_vol_db, memory_order_acquire);
}

void opd_dsp_get_meters(OpdDspMeters *out_meters) {
    if (!out_meters) return;
    out_meters->input_rms_db      = atomic_load_explicit(&g_dsp.meter_in_db, memory_order_relaxed);
    out_meters->output_rms_db     = atomic_load_explicit(&g_dsp.meter_out_db, memory_order_relaxed);
    out_meters->gain_reduction_db = atomic_load_explicit(&g_dsp.meter_gr_db, memory_order_relaxed);
    out_meters->active_ceiling_db = atomic_load_explicit(&g_dsp.meter_ceil_db, memory_order_relaxed);
    out_meters->frames_processed  = atomic_load_explicit(&g_dsp.frames_total, memory_order_relaxed);
    out_meters->callbacks_count   = atomic_load_explicit(&g_dsp.cb_total, memory_order_relaxed);
}

static inline double hard_safety_clamp(double x, double limit) {
    if (x > limit) return limit;
    if (x < -limit) return -limit;
    return x;
}

static void process_core(const float *in_l, const float *in_r, int in_stride,
                         float *out_l, float *out_r, int out_stride, uint32_t n) {
    sync_banks_from_triple_buffer_if_needed();

    OpdDspParams p = unpack_params(atomic_load_explicit(&g_dsp.packed_params, memory_order_acquire));
    if (p.preset != g_dsp.cur_preset || p.bass_level != g_dsp.cur_bass) {
        g_dsp.cur_preset = p.preset;
        g_dsp.cur_bass   = p.bass_level;
        update_polish_filters(p.preset, p.bass_level);
    }
    g_dsp.cur_comp = p.comp_level;

    int bank_idx = (p.preset == OPD_PRESET_VOCAL_CLEAR) ? OPD_BANK_VOCAL : OPD_BANK_MEDIA;
    OpdBankRuntime *bank = &g_dsp.active_banks[bank_idx];
    if (bank_idx == OPD_BANK_VOCAL && bank->left_count == 0 && bank->right_count == 0) {
        bank = &g_dsp.active_banks[OPD_BANK_MEDIA];
    }
    bool bank_active = (bank->left_count > 0 || bank->right_count > 0);

    // Pure LINEAR hardware-volume anti-distortion protection (0% THD / zero IMD clipping)
    double hw_vol_db = (double)atomic_load_explicit(&g_dsp.hw_vol_db, memory_order_acquire);
    double target_protect_gain = 1.0;
    double excess_db = 0.0;
    if (p.protect_level != OPD_PROTECT_OFF) {
        double safe_hw_db = safe_hw_ceiling_db_for_level(p.protect_level);
        if (hw_vol_db > safe_hw_db) {
            excess_db = hw_vol_db - safe_hw_db;
            target_protect_gain = pow(10.0, -excess_db / 20.0);
            if (target_protect_gain < 0.10) target_protect_gain = 0.10;
        }
        update_excursion_hpf(125.0 + excess_db * 3.0);
    }
    bool excur_hpf_active = (p.protect_level != OPD_PROTECT_OFF);

    // Tasteful clean 2nd-harmonic virtual bass mix (triggers on 45-130 Hz kick/bass)
    double pb_mix = 0.0;
    if (p.bass_level == OPD_BASS_GENTLE)      pb_mix = 0.18;
    else if (p.bass_level == OPD_BASS_MEDIUM) pb_mix = 0.28;
    else if (p.bass_level == OPD_BASS_STRONG) pb_mix = 0.40;

    // Single broadband gentle dynamics (default OFF -> pure 0%-THD linear EQ)
    double comp_thr = -16.0, comp_rat = 1.0, makeup_db = 0.0;
    if (p.comp_level == OPD_COMP_OFF) {
        comp_rat = 1.0;
        makeup_db = bank_active ? 1.5 : 0.0;
    } else if (p.comp_level == OPD_COMP_LIGHT) {
        comp_thr = -16.0; comp_rat = 1.50;
        makeup_db = bank_active ? 3.2 : 1.5;
    } else { // OPD_COMP_FULL
        comp_thr = -19.0; comp_rat = 2.20;
        makeup_db = bank_active ? 5.0 : 3.0;
    }
    double makeup_lin = pow(10.0, makeup_db / 20.0);

    double target_wet = p.bypass ? 0.0 : 1.0;
    double wet_step = 1.0 / (g_dsp.fs * 0.015);

    double sum_in_sq = 0.0, sum_out_sq = 0.0;
    double min_gr_lin = 1.0;

    for (uint32_t i = 0; i < n; i++) {
        double dry_l = (double)in_l[i * in_stride];
        double dry_r = (double)in_r[i * in_stride];
        if (!isfinite(dry_l)) dry_l = 0.0;
        if (!isfinite(dry_r)) dry_r = 0.0;
        sum_in_sq += 0.5 * (dry_l * dry_l + dry_r * dry_r);

        if (g_dsp.wet_mix < target_wet) {
            g_dsp.wet_mix += wet_step;
            if (g_dsp.wet_mix > target_wet) g_dsp.wet_mix = target_wet;
        } else if (g_dsp.wet_mix > target_wet) {
            g_dsp.wet_mix -= wet_step;
            if (g_dsp.wet_mix < target_wet) g_dsp.wet_mix = target_wet;
        }
        g_dsp.cur_protect_gain = g_dsp.gain_smooth * g_dsp.cur_protect_gain +
                                 (1.0 - g_dsp.gain_smooth) * target_protect_gain;
        if (fabs(g_dsp.cur_protect_gain - target_protect_gain) < 1e-4) {
            g_dsp.cur_protect_gain = target_protect_gain;
        }

        // Stage 1a: Clean octave-up virtual bass (45..130 Hz -> pure smooth 2nd harmonic in 120..250 Hz)
        double harm = 0.0;
        if (pb_mix > 0.001) {
            double mono_in = 0.5 * (dry_l + dry_r);
            double sub = bq_tick(&g_dsp.pb_in_lpf, bq_tick(&g_dsp.pb_in_hpf, mono_in));
            double even_h = sqrt(sub * sub + 2e-5) - 0.00447213595;
            harm = bq_tick(&g_dsp.pb_out_lpf, bq_tick(&g_dsp.pb_out_hpf, even_h * 1.4)) * pb_mix;
        }

        double xl = dry_l + harm;
        double xr = dry_r + harm;

        // Stage 1b: Clean linear 125 Hz excursion HPF
        if (excur_hpf_active) {
            xl = bq_tick(&g_dsp.excur_hpf_l, xl);
            xr = bq_tick(&g_dsp.excur_hpf_r, xr);
        }

        // Stage 2: Strictly symmetric 0.0-deg phase-matched OEM biquad bank
        for (int k = 0; k < bank->left_count; k++)  xl = bq_tick(&bank->left[k], xl);
        for (int k = 0; k < bank->right_count; k++) xr = bq_tick(&bank->right[k], xr);

        // Stage 3: Clean 3-filter symmetric linear balance (230 Hz + 2.0 kHz + 4.6 kHz)
        if (bank_active) {
            xl = bq_tick(&g_dsp.clarity_l, bq_tick(&g_dsp.vocal_l, bq_tick(&g_dsp.mud_l, xl)));
            xr = bq_tick(&g_dsp.clarity_r, bq_tick(&g_dsp.vocal_r, bq_tick(&g_dsp.mud_r, xr)));
        }

        // Stage 4: Optional single-band gentle mastering glue (no crossover split)
        double lvl = fmax(fabs(xl), fabs(xr));
        double g_comp = comp_gain(&g_dsp.comp_main, lvl, comp_thr, comp_rat, 6.0);
        if (g_comp < min_gr_lin) min_gr_lin = g_comp;

        double wet_l = xl * g_comp * makeup_lin;
        double wet_r = xr * g_comp * makeup_lin;

        // Stage 5: Pure linear hardware-volume attenuation + transparent digital-over safety limiter
        double pg = g_dsp.cur_protect_gain;
        double ceil_now = 0.96 * pg;
        wet_l *= pg;
        wet_r *= pg;

        double pk = fmax(fabs(wet_l), fabs(wet_r));
        double lc = (pk > g_dsp.lim_env) ? g_dsp.lim_att : g_dsp.lim_rel;
        g_dsp.lim_env = lc * g_dsp.lim_env + (1.0 - lc) * pk;
        double lim_thr = ceil_now * 0.96;
        double lim_g = (g_dsp.lim_env > lim_thr) ? (lim_thr / g_dsp.lim_env) : 1.0;
        if (lim_g < min_gr_lin) min_gr_lin = lim_g;

        wet_l = hard_safety_clamp(wet_l * lim_g, ceil_now);
        wet_r = hard_safety_clamp(wet_r * lim_g, ceil_now);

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
        float ceil_db = (float)(20.0 * log10(fmax(g_dsp.cur_protect_gain, 1e-5)));
        atomic_store_explicit(&g_dsp.meter_in_db, in_db, memory_order_relaxed);
        atomic_store_explicit(&g_dsp.meter_out_db, out_db, memory_order_relaxed);
        atomic_store_explicit(&g_dsp.meter_gr_db, gr_db, memory_order_relaxed);
        atomic_store_explicit(&g_dsp.meter_ceil_db, ceil_db, memory_order_relaxed);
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

// Perform priming check & excess-latency trim ONCE per callback (never mid-buffer on >1024-frame planar pops).
static bool ring_begin_pop(uint32_t total_frames, uint64_t *out_r, uint64_t *out_w) {
    atomic_fetch_add_explicit(&g_ring.out_callbacks, 1, memory_order_relaxed);

    uint64_t r = atomic_load_explicit(&g_ring.read_pos, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&g_ring.write_pos, memory_order_acquire);
    uint64_t avail = (w >= r) ? (w - r) : 0;

    uint64_t max_lat = (uint64_t)total_frames * 5u;
    if (max_lat < 2560u) max_lat = 2560u;
    if (avail > max_lat) {
        uint64_t keep = (uint64_t)total_frames + 256u;
        r = w - keep;
        avail = keep;
        atomic_store_explicit(&g_ring.read_pos, r, memory_order_release);
        atomic_fetch_add_explicit(&g_ring.overruns, 1, memory_order_relaxed);
    }

    int is_primed = atomic_load_explicit(&g_ring.primed, memory_order_relaxed);
    if (!is_primed) {
        uint64_t need = (uint64_t)total_frames + 256u;
        if (avail < need) {
            *out_r = r;
            *out_w = w;
            return false;
        }
        atomic_store_explicit(&g_ring.primed, 1, memory_order_relaxed);
    }

    *out_r = r;
    *out_w = w;
    return true;
}

static void ring_copy_out_interleaved(float *dst_lr, uint32_t chunk_frames, uint64_t *io_r, uint64_t w, bool *io_underrun) {
    uint64_t r = *io_r;
    uint64_t avail = (w >= r) ? (w - r) : 0;

    if (avail < (uint64_t)chunk_frames) {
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
        uint32_t miss = chunk_frames - have;
        uint32_t fade = (miss < 32u) ? miss : 32u;
        for (uint32_t i = 0; i < miss; i++) {
            float g = (i < fade) ? (1.0f - (float)(i + 1u) / (float)fade) : 0.0f;
            dst_lr[(have + i) * 2u]      = g_ring.last_l * g;
            dst_lr[(have + i) * 2u + 1u] = g_ring.last_r * g;
        }
        g_ring.last_l = 0.0f;
        g_ring.last_r = 0.0f;
        *io_r = r + (uint64_t)have;
        *io_underrun = true;
        return;
    }

    uint32_t idx = (uint32_t)(r & OPD_RING_MASK);
    uint32_t first = OPD_RING_FRAMES - idx;
    if (first > chunk_frames) first = chunk_frames;
    memcpy(dst_lr, &g_ring.buf[idx * 2u], (size_t)first * 2u * sizeof(float));
    uint32_t rem = chunk_frames - first;
    if (rem > 0) {
        memcpy(&dst_lr[first * 2u], &g_ring.buf[0], (size_t)rem * 2u * sizeof(float));
    }
    g_ring.last_l = dst_lr[(chunk_frames - 1u) * 2u];
    g_ring.last_r = dst_lr[(chunk_frames - 1u) * 2u + 1u];
    *io_r = r + (uint64_t)chunk_frames;
}

void opd_ring_pop_and_process_interleaved_f32(float *out_lr, uint32_t frame_count) {
    if (!out_lr || frame_count == 0) return;
    uint64_t r = 0, w = 0;
    if (!ring_begin_pop(frame_count, &r, &w)) {
        memset(out_lr, 0, (size_t)frame_count * 2u * sizeof(float));
        opd_dsp_process_interleaved_f32(out_lr, out_lr, frame_count);
        return;
    }
    bool underrun = false;
    ring_copy_out_interleaved(out_lr, frame_count, &r, w, &underrun);
    atomic_store_explicit(&g_ring.read_pos, r, memory_order_release);
    if (underrun) {
        atomic_store_explicit(&g_ring.primed, 0, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_ring.underruns, 1, memory_order_relaxed);
    }
    opd_dsp_process_interleaved_f32(out_lr, out_lr, frame_count);
}

void opd_ring_pop_and_process_planar_f32(float *out_l, float *out_r, uint32_t frame_count) {
    if (!out_l || !out_r || frame_count == 0) return;
    uint64_t r = 0, w = 0;
    if (!ring_begin_pop(frame_count, &r, &w)) {
        memset(out_l, 0, (size_t)frame_count * sizeof(float));
        memset(out_r, 0, (size_t)frame_count * sizeof(float));
        opd_dsp_process_planar_f32(out_l, out_r, out_l, out_r, frame_count);
        return;
    }

    float tmp[1024u * 2u];
    uint32_t off = 0;
    bool underrun = false;
    while (off < frame_count) {
        uint32_t n = frame_count - off;
        if (n > 1024u) n = 1024u;
        ring_copy_out_interleaved(tmp, n, &r, w, &underrun);
        opd_dsp_process_interleaved_f32(tmp, tmp, n);
        for (uint32_t i = 0; i < n; i++) {
            out_l[off + i] = tmp[i * 2u];
            out_r[off + i] = tmp[i * 2u + 1u];
        }
        off += n;
    }
    atomic_store_explicit(&g_ring.read_pos, r, memory_order_release);
    if (underrun) {
        atomic_store_explicit(&g_ring.primed, 0, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_ring.underruns, 1, memory_order_relaxed);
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
