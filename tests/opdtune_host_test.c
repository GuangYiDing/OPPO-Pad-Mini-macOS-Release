// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Gate C Real-Source Host Unit Test for tools/tablet/OPDTune/dsp_engine.c.
// Compiled directly against production C11 DSP & lock-free SPSC ring buffer with
// -Wall -Wextra -Werror -fsanitize=address,undefined. Zero proprietary OEM data.

#include "dsp_engine.h"

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static OpdBiquadCoeffs make_rbj_peaking(double fs, double fc, double Q, double gain_db) {
    double A = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * fc / fs;
    double cw = cos(w0), sw = sin(w0);
    double alpha = sw / (2.0 * Q);
    double a0 = 1.0 + alpha / A;
    OpdBiquadCoeffs c;
    c.b0 = (1.0 + alpha * A) / a0;
    c.b1 = (-2.0 * cw) / a0;
    c.b2 = (1.0 - alpha * A) / a0;
    c.a1 = (-2.0 * cw) / a0;
    c.a2 = (1.0 - alpha / A) / a0;
    return c;
}

static double measure_sine_rms(double fs, double freq_hz, double amp, uint32_t settle_frames, uint32_t meas_frames) {
    uint32_t total = settle_frames + meas_frames;
    float *in_buf = (float *)calloc((size_t)total * 2u, sizeof(float));
    float *out_buf = (float *)calloc((size_t)total * 2u, sizeof(float));
    assert(in_buf && out_buf);

    for (uint32_t i = 0; i < total; i++) {
        float s = (float)(amp * sin(2.0 * M_PI * freq_hz * (double)i / fs));
        in_buf[2u * i] = s;
        in_buf[2u * i + 1u] = s;
    }

    // Process in realistic CoreAudio 512-frame blocks
    uint32_t off = 0;
    while (off < total) {
        uint32_t n = total - off;
        if (n > 512u) n = 512u;
        opd_dsp_process_interleaved_f32(&in_buf[off * 2u], &out_buf[off * 2u], n);
        off += n;
    }

    double sum_sq = 0.0;
    for (uint32_t i = settle_frames; i < total; i++) {
        double l = (double)out_buf[2u * i];
        double r = (double)out_buf[2u * i + 1u];
        assert(isfinite(l) && isfinite(r));
        sum_sq += 0.5 * (l * l + r * r);
    }

    free(in_buf);
    free(out_buf);
    return sqrt(sum_sq / (double)meas_frames);
}

static void test_stability_validator(void) {
    OpdBiquadCoeffs good = make_rbj_peaking(48000.0, 5000.0, 2.0, -12.0);
    assert(opd_dsp_is_biquad_stable(&good));

    OpdBiquadCoeffs bad_a2 = {1.0, 0.0, 0.0, 0.0, 1.05};
    assert(!opd_dsp_is_biquad_stable(&bad_a2));

    OpdBiquadCoeffs bad_a1 = {1.0, 0.0, 0.0, 1.95, 0.90}; // |a1| >= 1 + a2
    assert(!opd_dsp_is_biquad_stable(&bad_a1));

    OpdBiquadCoeffs bad_nan = {NAN, 0.0, 0.0, 0.0, 0.0};
    assert(!opd_dsp_is_biquad_stable(&bad_nan));

    opd_dsp_init(48000.0);
    opd_dsp_clear_filter_banks();
    assert(!opd_dsp_has_calibration());
    assert(!opd_dsp_set_filter_bank(OPD_BANK_MEDIA, &bad_a2, 1, &good, 1));
    assert(!opd_dsp_set_filter_bank(OPD_BANK_MEDIA, &good, OPD_MAX_BIQUADS_PER_CH + 1, &good, 1));
    assert(!opd_dsp_has_calibration());
}

static void test_uncalibrated_passthrough_and_bypass(void) {
    const double fs = 48000.0;
    opd_dsp_init(fs);
    opd_dsp_clear_filter_banks();
    OpdDspParams p = {OPD_PRESET_PURE_HIFI, OPD_COMP_OFF, OPD_BASS_OFF, 0, OPD_PROTECT_OFF};
    opd_dsp_set_params(p);

    // At -20 dBFS (amp=0.1), uncalibrated PURE_HIFI with BASS_OFF should be ~unity gain (LR4 sum is flat)
    double rms_1k = measure_sine_rms(fs, 1000.0, 0.1, 4096, 4096);
    double expected = 0.1 / sqrt(2.0);
    double diff_db = 20.0 * log10(rms_1k / expected);
    assert(fabs(diff_db) < 0.25);

    // Smooth bypass crossfade reaches bit-exact dry signal after > 15 ms (720 frames)
    p.bypass = 1;
    opd_dsp_set_params(p);
    float dry[2048 * 2];
    float out[2048 * 2];
    for (uint32_t i = 0; i < 2048; i++) {
        dry[2u * i] = 0.25f * sinf((float)(2.0 * M_PI * 1000.0 * i / fs));
        dry[2u * i + 1u] = -0.25f * cosf((float)(2.0 * M_PI * 1000.0 * i / fs));
    }
    opd_dsp_process_interleaved_f32(dry, out, 2048);
    for (uint32_t i = 1500; i < 2048; i++) {
        assert(fabsf(out[2u * i] - dry[2u * i]) < 1e-5f);
        assert(fabsf(out[2u * i + 1u] - dry[2u * i + 1u]) < 1e-5f);
    }
}

static void test_dynamic_bank_notch_and_vocal_switch(void) {
    const double fs = 48000.0;
    opd_dsp_init(fs);
    opd_dsp_clear_filter_banks();

    OpdBiquadCoeffs notch5k = make_rbj_peaking(fs, 5000.0, 2.0, -12.0);
    OpdBiquadCoeffs boost2k = make_rbj_peaking(fs, 2000.0, 1.5, +6.0);

    assert(opd_dsp_set_filter_bank(OPD_BANK_MEDIA, &notch5k, 1, &notch5k, 1));
    assert(opd_dsp_set_filter_bank(OPD_BANK_VOCAL, &boost2k, 1, &boost2k, 1));
    assert(opd_dsp_has_calibration());
    assert(opd_dsp_get_bank_stage_count(OPD_BANK_MEDIA, 0) == 1);
    assert(opd_dsp_get_bank_stage_count(OPD_BANK_VOCAL, 1) == 1);

    // Media bank: 5 kHz notch (-12 dB) + wide 4.2 kHz clarity (+2.8 dB) -> net ~ -9 dB at 5 kHz vs 1 kHz
    OpdDspParams pm = {OPD_PRESET_PURE_HIFI, OPD_COMP_OFF, OPD_BASS_OFF, 0, OPD_PROTECT_OFF};
    opd_dsp_set_params(pm);
    opd_dsp_reset();
    double r1k = measure_sine_rms(fs, 1000.0, 0.05, 4096, 4096);
    opd_dsp_reset();
    double r5k = measure_sine_rms(fs, 5000.0, 0.05, 4096, 4096);
    double notch_db = 20.0 * log10(r5k / r1k);
    assert(notch_db < -6.0 && notch_db > -12.0);

    // Vocal bank: 2 kHz (+6 dB) with smooth -0.8 dB trim -> boosted > +3.5 dB relative to 1 kHz
    OpdDspParams pv = {OPD_PRESET_VOCAL_CLEAR, OPD_COMP_OFF, OPD_BASS_OFF, 0, OPD_PROTECT_OFF};
    opd_dsp_set_params(pv);
    opd_dsp_reset();
    double v1k = measure_sine_rms(fs, 1000.0, 0.05, 4096, 4096);
    opd_dsp_reset();
    double v2k = measure_sine_rms(fs, 2000.0, 0.05, 4096, 4096);
    double boost_db = 20.0 * log10(v2k / v1k);
    assert(boost_db > 3.5 && boost_db < 7.5);

    // Zero-phase-difference symmetry invariant: even if L & R in calibration JSON differ,
    // runtime filtering applies an identical minimum-phase chain to both channels so mono
    // center vocals remain 100% phase-locked (|out_l - out_r| < 1e-6).
    OpdBiquadCoeffs asym_l = make_rbj_peaking(fs, 1500.0, 1.2, -4.0);
    OpdBiquadCoeffs asym_r = make_rbj_peaking(fs, 1500.0, 1.2, +2.0);
    assert(opd_dsp_set_filter_bank(OPD_BANK_MEDIA, &asym_l, 1, &asym_r, 1));
    opd_dsp_set_params(pm);
    opd_dsp_reset();
    float mono_in[2048 * 2];
    float sym_out[2048 * 2];
    for (uint32_t i = 0; i < 2048; i++) {
        float s = 0.15f * sinf((float)(2.0 * M_PI * 1500.0 * i / fs));
        mono_in[2u * i] = s;
        mono_in[2u * i + 1u] = s;
    }
    opd_dsp_process_interleaved_f32(mono_in, sym_out, 2048);
    for (uint32_t i = 0; i < 2048; i++) {
        assert(fabsf(sym_out[2u * i] - sym_out[2u * i + 1u]) < 1e-6f);
    }
}

static void test_powerbass_dynamics_and_safety_limiter(void) {
    const double fs = 48000.0;
    opd_dsp_init(fs);
    opd_dsp_clear_filter_banks();

    // 1. PowerBass harmonic synthesis on 80 Hz tone produces extra 160 Hz / 240 Hz energy
    const uint32_t N = 8192;
    float *in_buf = (float *)calloc(N * 2u, sizeof(float));
    float *out_off = (float *)calloc(N * 2u, sizeof(float));
    float *out_str = (float *)calloc(N * 2u, sizeof(float));
    assert(in_buf && out_off && out_str);
    for (uint32_t i = 0; i < N; i++) {
        float s = 0.25f * sinf((float)(2.0 * M_PI * 80.0 * i / fs));
        in_buf[2u * i] = s;
        in_buf[2u * i + 1u] = s;
    }

    OpdDspParams p_off = {OPD_PRESET_PURE_HIFI, OPD_COMP_OFF, OPD_BASS_OFF, 0, OPD_PROTECT_OFF};
    opd_dsp_set_params(p_off);
    opd_dsp_reset();
    opd_dsp_process_interleaved_f32(in_buf, out_off, N);

    OpdDspParams p_str = {OPD_PRESET_NATURAL_MUSIC, OPD_COMP_OFF, OPD_BASS_STRONG, 0, OPD_PROTECT_OFF};
    opd_dsp_set_params(p_str);
    opd_dsp_reset();
    opd_dsp_process_interleaved_f32(in_buf, out_str, N);

    // Exact integer-period DFT (48000 / 80 = 600 samples/cycle; 6 cycles = 3600 samples)
    // eliminates fundamental spectral leakage at 160 Hz (2nd) and 240 Hz (3rd) harmonics.
    double h_off = 0.0, h_str = 0.0;
    for (int mult = 2; mult <= 3; mult++) {
        double f = 80.0 * (double)mult;
        double co = 0.0, so = 0.0, cs = 0.0, ss = 0.0;
        for (uint32_t i = 3600; i < 7200; i++) {
            double ang = 2.0 * M_PI * f * (double)i / fs;
            co += (double)out_off[2u * i] * cos(ang);
            so += (double)out_off[2u * i] * sin(ang);
            cs += (double)out_str[2u * i] * cos(ang);
            ss += (double)out_str[2u * i] * sin(ang);
        }
        h_off += hypot(co, so);
        h_str += hypot(cs, ss);
    }
    assert(h_str > 3.0 && h_str > h_off * 1000.0);

    // 2. Dynamics: COMP_FULL produces measurable gain reduction compared to COMP_OFF
    OpdDspParams p_full = {OPD_PRESET_CINEMA_FULL, OPD_COMP_FULL, OPD_BASS_OFF, 0, OPD_PROTECT_OFF};
    opd_dsp_set_params(p_full);
    opd_dsp_reset();
    (void)measure_sine_rms(fs, 1000.0, 0.5, 4096, 4096);
    OpdDspMeters m_full;
    opd_dsp_get_meters(&m_full);
    assert(m_full.gain_reduction_db < -2.0f);

    // 3. Safety peak limiter & NaN/Inf resilience on extreme +/-4.0 + NaN spikes
    for (uint32_t i = 0; i < N; i++) {
        in_buf[2u * i] = (i == 100) ? NAN : ((i % 2 == 0) ? 4.0f : -4.0f);
        in_buf[2u * i + 1u] = (i == 200) ? INFINITY : -3.5f;
    }
    opd_dsp_process_interleaved_f32(in_buf, out_str, N);
    for (uint32_t i = 0; i < N * 2u; i++) {
        assert(isfinite(out_str[i]));
        assert(fabsf(out_str[i]) <= 0.97f);
    }

    free(in_buf);
    free(out_off);
    free(out_str);
}

static void test_volume_linked_speaker_protection(void) {
    const double fs = 48000.0;
    opd_dsp_init(fs);
    opd_dsp_clear_filter_banks();

    OpdDspParams p = {OPD_PRESET_NATURAL_MUSIC, OPD_COMP_LIGHT, OPD_BASS_OFF, 0, OPD_PROTECT_STANDARD};
    opd_dsp_set_params(p);

    // 1. Sub-bass excursion HPF attenuates 45 Hz rumble by > 12 dB relative to 1 kHz
    opd_dsp_set_hw_volume_db(-12.0f);
    opd_dsp_reset();
    double r1k = measure_sine_rms(fs, 1000.0, 0.08, 4096, 4096);
    opd_dsp_reset();
    double r45 = measure_sine_rms(fs, 45.0, 0.08, 4096, 4096);
    assert(20.0 * log10(r45 / r1k) < -12.0);

    // 2. At max OS volume (0.0 dB), STANDARD protection (-12.0 dB ceiling) strictly clamps
    //    every sample below 10^(-12/20) ~= 0.2512 + tiny margin (zero amp/cone clipping!)
    opd_dsp_set_hw_volume_db(0.0f);
    const uint32_t N = 4096;
    float in_buf[4096 * 2];
    float out_buf[4096 * 2];
    for (uint32_t i = 0; i < N; i++) {
        float s = 0.95f * sinf((float)(2.0 * M_PI * 1000.0 * i / fs));
        in_buf[2u * i] = s;
        in_buf[2u * i + 1u] = s;
    }
    opd_dsp_process_interleaved_f32(in_buf, out_buf, N);
    // After 15 ms ceiling smoothing (720 frames), every peak must stay <= 0.26 (~ -11.7 dBFS)
    double expected_ceil = pow(10.0, -12.0 / 20.0);
    for (uint32_t i = 2048; i < N * 2u; i++) {
        assert(isfinite(out_buf[i]));
        assert(fabsf(out_buf[i]) <= (float)(expected_ceil + 0.01));
    }
    OpdDspMeters m;
    opd_dsp_get_meters(&m);
    assert(m.active_ceiling_db < -11.5f && m.active_ceiling_db > -12.5f);
}

static void test_spsc_ring_buffer_wrap_overrun_and_underrun(void) {
    opd_dsp_init(48000.0);
    opd_dsp_clear_filter_banks();
    OpdDspParams p = {OPD_PRESET_PURE_HIFI, OPD_COMP_OFF, OPD_BASS_OFF, 1, OPD_PROTECT_OFF}; // bypass for exact sample checks
    opd_dsp_set_params(p);
    opd_ring_reset();

    float blk_in[512 * 2];
    float blk_out[512 * 2];
    for (uint32_t i = 0; i < 512; i++) {
        blk_in[2u * i] = 0.2f;
        blk_in[2u * i + 1u] = -0.2f;
    }

    // 1. Before priming (< 512 + 256 frames), pop outputs silence and stays unprimed
    opd_ring_push_interleaved_f32(blk_in, 512);
    opd_ring_pop_and_process_interleaved_f32(blk_out, 512);
    for (uint32_t i = 0; i < 512 * 2u; i++) {
        assert(fabsf(blk_out[i]) < 1e-6f);
    }

    // 2. Push second 512 frames -> now 1024 >= 768 (primed!), wrap across > 16384 frames (40 blocks)
    opd_ring_push_interleaved_f32(blk_in, 512);
    for (int iter = 0; iter < 40; iter++) {
        opd_ring_pop_and_process_interleaved_f32(blk_out, 512);
        opd_ring_push_interleaved_f32(blk_in, 512);
    }
    // After > 15ms bypass crossfade, output matches input cleanly with 0 underruns / 0 overruns
    for (uint32_t i = 0; i < 512; i++) {
        assert(fabsf(blk_out[2u * i] - 0.2f) < 1e-4f);
        assert(fabsf(blk_out[2u * i + 1u] + 0.2f) < 1e-4f);
    }
    OpdRingStats st;
    opd_ring_get_stats(&st);
    assert(st.underruns == 0);
    assert(st.overruns == 0);

    // 3. Planar push & planar pop across > 1024 frames (chunked path must check priming ONCE,
    //    never re-triggering priming silence mid-buffer and incrementing out_callbacks exactly once).
    opd_ring_reset();
    float pl_l[1800], pl_r[1800], out_l[1800], out_r[1800];
    for (uint32_t i = 0; i < 1800; i++) {
        pl_l[i] = 0.3f;
        pl_r[i] = -0.3f;
    }
    // Push 1800 frames, pop 1500 frames: 1800 >= 1500+256 -> primed ONCE for the whole 1500-frame pop!
    // Under the old bug, chunk 2 (476 frames) saw 776 frames left and incremented out_callbacks twice.
    opd_ring_push_planar_f32(pl_l, pl_r, 1800);
    opd_ring_pop_and_process_planar_f32(out_l, out_r, 1500);
    opd_ring_get_stats(&st);
    assert(st.out_callbacks == 1);
    assert(st.underruns == 0);
    assert(st.fill_frames == 300);
    for (uint32_t i = 1024; i < 1500; i++) {
        assert(isfinite(out_l[i]) && isfinite(out_r[i]));
        assert(fabsf(out_l[i] - 0.3f) < 1e-4f);
        assert(fabsf(out_r[i] + 0.3f) < 1e-4f);
    }

    // 4. Underrun fades smoothly to 0 and increments underruns counter
    opd_ring_reset();
    opd_ring_push_interleaved_f32(blk_in, 512);
    opd_ring_push_interleaved_f32(blk_in, 300); // total 812 -> primed on first 512 pop, leaves 300
    opd_ring_pop_and_process_interleaved_f32(blk_out, 512);
    opd_ring_pop_and_process_interleaved_f32(blk_out, 512); // triggers underrun after 300 frames
    opd_ring_get_stats(&st);
    assert(st.underruns == 1);
    assert(fabsf(blk_out[511 * 2u]) < 1e-5f); // faded cleanly to zero

    // 5. Overrun latency trim caps excess fill and increments overruns
    opd_ring_reset();
    for (int iter = 0; iter < 8; iter++) {
        opd_ring_push_interleaved_f32(blk_in, 512); // 4096 frames > 2560 trim threshold
    }
    opd_ring_pop_and_process_interleaved_f32(blk_out, 512);
    opd_ring_get_stats(&st);
    assert(st.overruns >= 1);
    assert(st.fill_frames <= 512);
}

typedef struct {
    _Atomic int done;
} ReloadStressCtx;

static void *reload_writer_thread(void *arg) {
    ReloadStressCtx *ctx = (ReloadStressCtx *)arg;
    const double fs = 48000.0;
    OpdBiquadCoeffs bank_a[2] = {
        make_rbj_peaking(fs, 5000.0, 2.0, -10.0),
        make_rbj_peaking(fs, 1200.0, 1.0, +2.0),
    };
    OpdBiquadCoeffs bank_b[2] = {
        make_rbj_peaking(fs, 4500.0, 1.8, -8.0),
        make_rbj_peaking(fs, 2000.0, 1.2, +3.0),
    };
    for (int iter = 0; iter < 1500; iter++) {
        if (iter % 3 == 0) {
            assert(opd_dsp_set_filter_bank(OPD_BANK_MEDIA, bank_a, 2, bank_a, 2));
            assert(opd_dsp_get_bank_stage_count(OPD_BANK_MEDIA, 0) == 2);
        } else if (iter % 3 == 1) {
            assert(opd_dsp_set_filter_bank(OPD_BANK_MEDIA, bank_b, 2, bank_b, 2));
            assert(opd_dsp_get_bank_stage_count(OPD_BANK_MEDIA, 1) == 2);
        } else {
            opd_dsp_clear_filter_banks();
            assert(opd_dsp_get_bank_stage_count(OPD_BANK_MEDIA, 0) == 0);
        }
    }
    atomic_store_explicit(&ctx->done, 1, memory_order_release);
    return NULL;
}

static void test_concurrent_triple_buffer_bank_reload(void) {
    const double fs = 48000.0;
    opd_dsp_init(fs);
    OpdDspParams p = {OPD_PRESET_NATURAL_MUSIC, OPD_COMP_OFF, OPD_BASS_OFF, 0, OPD_PROTECT_STANDARD};
    opd_dsp_set_params(p);
    opd_dsp_set_hw_volume_db(-12.0f);

    ReloadStressCtx ctx;
    atomic_init(&ctx.done, 0);
    pthread_t th;
    assert(pthread_create(&th, NULL, reload_writer_thread, &ctx) == 0);

    float in_blk[256 * 2];
    float out_blk[256 * 2];
    for (uint32_t i = 0; i < 256; i++) {
        float s = 0.25f * sinf((float)(2.0 * M_PI * 1000.0 * i / fs));
        in_blk[2u * i] = s;
        in_blk[2u * i + 1u] = s;
    }

    int blocks = 0;
    while (atomic_load_explicit(&ctx.done, memory_order_acquire) == 0 || blocks < 64) {
        opd_dsp_process_interleaved_f32(in_blk, out_blk, 256);
        for (uint32_t i = 0; i < 256 * 2u; i++) {
            assert(isfinite(out_blk[i]));
            assert(fabsf(out_blk[i]) <= 1.0f);
        }
        blocks++;
    }
    assert(pthread_join(th, NULL) == 0);
}

int main(void) {
    test_stability_validator();
    test_uncalibrated_passthrough_and_bypass();
    test_dynamic_bank_notch_and_vocal_switch();
    test_powerbass_dynamics_and_safety_limiter();
    test_volume_linked_speaker_protection();
    test_spsc_ring_buffer_wrap_overrun_and_underrun();
    test_concurrent_triple_buffer_bank_reload();
    printf("PASS: opdtune_host_test (7/7 suites: stability, passthrough/bypass, dynamic banks, powerbass/limiter, vol-protect, spsc ring, concurrent reload)\n");
    return 0;
}
