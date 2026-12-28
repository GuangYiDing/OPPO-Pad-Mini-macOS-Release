// SPDX-License-Identifier: BSD-2-Clause-Patent
// FP16 packet sequence follows sqlsec/Snapdragon-Hackintosh eaa3489, npu_hmx.h.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
#include "pool.h"
#include "hvx_math.h"
#include "hmx_packets.h"

enum { VTCM_BYTES = 3u << 20, STREAM_BYTES = 96u << 20, FMA_BATCHES = 512, HMX_BATCHES = 1024 };
typedef struct {
    volatile Vec *memory;
    uint32_t vectors, passes, kind;
    uint32_t check[MAX_WORKERS];
} RateJob;

static void streamBand(unsigned id, unsigned nt, void *ctx) {
    RateJob *p = ctx;
    unsigned chunk = p->vectors / nt;
    unsigned start = id * chunk, end = id + 1 == nt ? p->vectors : start + chunk;
    volatile Vec *mem = p->memory;
    if (p->kind == OPD_NPU_RAW_DDR_READ || p->kind == OPD_NPU_RAW_VTCM_READ) {
        Vec a = Q6_V_vzero(), b = a, c = a, d = a;
        for (unsigned round = 0; round < p->passes; ++round) {
            unsigned i = start;
            for (; i + 3 < end; i += 4) {
                a = Q6_Vw_vadd_VwVw(a, mem[i]);
                b = Q6_Vw_vadd_VwVw(b, mem[i + 1]);
                c = Q6_Vw_vadd_VwVw(c, mem[i + 2]);
                d = Q6_Vw_vadd_VwVw(d, mem[i + 3]);
            }
            for (; i < end; ++i) a = Q6_Vw_vadd_VwVw(a, mem[i]);
        }
        Vec sum = Q6_Vw_vadd_VwVw(Q6_Vw_vadd_VwVw(a, b), Q6_Vw_vadd_VwVw(c, d));
        p->check[id] = (unsigned)Q6_R_vextract_VR(sum, 0) == (end - start) * p->passes;
    } else {
        Vec v = Q6_V_vsplat_R(17 + id);
        for (unsigned round = 0; round < p->passes; ++round)
            for (unsigned i = start; i < end; ++i) mem[i] = v;
        __asm__ volatile("syncht" ::: "memory");
        p->check[id] = (unsigned)Q6_R_vextract_VR(mem[start], 0) == 17 + id &&
                       (unsigned)Q6_R_vextract_VR(mem[end - 1], 0) == 17 + id;
    }
}

static void fmaBand(unsigned id, unsigned nt, void *ctx) {
    (void)nt;
    RateJob *p = ctx;
    // Count FP16 input MACs with FP32 accumulation, as in the kernels.
    volatile unsigned seed[4] = {0x3c00, 0x3c00, 0x3c00, 0x3c00};
    Vec one = broadcast(0x3c00);
    unsigned ok = 1;
    for (unsigned r = 0; r < FMA_BATCHES; ++r) {
        HVX_VectorPair x[4] = {0};
        Vec a[4];
        for (unsigned k = 0; k < 4; ++k) a[k] = broadcast(seed[k]);
#pragma clang loop unroll(disable)
        for (unsigned j = 0; j < 256; ++j) {
#pragma clang loop unroll(full)
            for (unsigned k = 0; k < 4; ++k) x[k] = Q6_Wsf_vmpyacc_WsfVhfVhf(x[k], a[k], one);
        }
        for (unsigned k = 0; k < 4; ++k) {
            ok &= (unsigned)Q6_R_vextract_VR(Q6_V_lo_W(x[k]), 0) == 0x43800000u;
            ok &= (unsigned)Q6_R_vextract_VR(Q6_V_hi_W(x[k]), 0) == 0x43800000u;
        }
    }
    p->check[id] = ok;
}

static void timeHmx(Scratch *lease, OpdNpuRate *rate) {
    Half *scale = (Half *)(((uintptr_t)lease->base + 2047u) & ~(uintptr_t)2047u);
    Half *a = scale + 1024, *b = a + 32 * 1024, *dst = b + 32 * 1024;
    hmx_init_scales_1_0(scale);
    __builtin_memset(a, 0, 2 * 32 * 2048);
    for (unsigned i = 0; i < 32; ++i)
        for (unsigned j = 0; j < 32; ++j)
            a[i * 1024 + tileIndex(j, j)] = b[i * 1024 + tileIndex(j, j)] = 0x3c00;
    __asm__ volatile("syncht" ::: "memory");
    uint64_t us = HAP_perf_get_time_us(), cycles = readCycles();
    for (unsigned i = 0; i < HMX_BATCHES; ++i) {
        hmx_clracc_f16();
        hmx_load_mpy_deep_f16(a, b, 32 * 2048 - 1);
        hmx_set_bias_vtcm(scale);
        hmx_store_after_f16(dst, 0);
    }
    __asm__ volatile("syncht" ::: "memory");
    rate->cycles = (uint32_t)(readCycles() - cycles);
    rate->us = (uint32_t)(HAP_perf_get_time_us() - us);
    rate->threads = 1;
    rate->units = 32 * HMX_BATCHES;
    rate->check = 1;
    for (unsigned i = 0; i < 32; ++i)
        for (unsigned j = 0; j < 32; ++j) rate->check &= dst[tileIndex(i, j)] == (i == j ? 0x5000 : 0);
}

int rawRate(unsigned kind, unsigned threads, Buffer ddr, OpdNpuRate *rate) {
    Scratch lease = {0};
    bool hmx = kind == OPD_NPU_RAW_HMX;
    bool vtcm = kind == OPD_NPU_RAW_VTCM_READ || kind == OPD_NPU_RAW_VTCM_WRITE;
    if (vtcm || hmx) {
        int rc = scratchAcquire(&lease, hmx ? 196608 : VTCM_BYTES, hmx);
        if (rc) return rc;
    }
    if (hmx) {
        if (!lease.locked) {
            scratchRelease(&lease);
            return OPD_NPU_HMX_UNAVAILABLE;
        }
        timeHmx(&lease, rate);
    } else {
        bool fma = kind == OPD_NPU_RAW_HVX_FMA;
        unsigned bytes = vtcm ? VTCM_BYTES : OPD_NPU_RAW_DDR_BYTES;
        RateJob job = {.kind = kind,
                       .memory = vtcm ? lease.base : ddr.ptr,
                       .vectors = bytes / 128,
                       .passes = STREAM_BYTES / bytes};
        if (kind == OPD_NPU_RAW_DDR_READ || kind == OPD_NPU_RAW_VTCM_READ) {
            Vec one = Q6_V_vsplat_R(1);
            for (unsigned i = 0; i < job.vectors; ++i) job.memory[i] = one;
            if (!vtcm) flushOutput(ddr.ptr, ddr.bytes);
        }
        __asm__ volatile("syncht" ::: "memory");
        uint64_t us = HAP_perf_get_time_us(), cycles = readCycles();
        rate->threads = parallel(threads, fma ? fmaBand : streamBand, &job);
        rate->cycles = (uint32_t)(readCycles() - cycles);
        rate->us = (uint32_t)(HAP_perf_get_time_us() - us);
        rate->units = fma ? threads * FMA_BATCHES * 256 * 4 * 64 : STREAM_BYTES;
        rate->check = 1;
        for (unsigned i = 0; i < threads; ++i) rate->check &= job.check[i];
    }
    scratchRelease(&lease);
    return 0;
}

#include "fp_probe.h"
void fpProbe(const void *input, void *output) {
    Vec x = load(input, 128), one = broadcast(0x3c00), zero = Q6_V_vzero();
    Vec *out = output;
    out[0] = x;
    out[1] = one;
    out[2] = Q6_V_vsplat_R(0x3c003c00);
    out[3] = Q6_Vhf_vadd_VhfVhf(x, one);
    out[4] = Q6_Vhf_vmpy_VhfVhf(x, one);
    Vec z = zero;
    __asm__ volatile("%0.hf += vmpy(%1.hf,%2.hf)" : "+v"(z) : "v"(x), "v"(one));
    out[5] = z;
    HVX_VectorPair s = Q6_Wsf_vmpy_VhfVhf(x, one), q = Q6_Wqf32_vmpy_VhfVhf(x, one);
    Vec e = Q6_V_lo_W(s), o = Q6_V_hi_W(s);
    out[6] = e;
    out[7] = o;
    out[8] = Q6_Vsf_equals_Vqf32(Q6_V_lo_W(q));
    out[9] = Q6_Vsf_equals_Vqf32(Q6_V_hi_W(q));
    out[10] = Q6_Vhf_equals_Wqf32(q);
    out[11] = narrow(e, o);
    out[12] =
        Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(Q6_Vqf32_vadd_VsfVsf(o, zero), Q6_Vqf32_vadd_VsfVsf(e, zero)));
    out[13] = Q6_Vhf_vcvt_VsfVsf(o, e);
    HVX_VectorPair c = Q6_Wsf_vcvt_Vhf(x);
    out[14] = Q6_V_lo_W(c);
    out[15] = Q6_V_hi_W(c);
    out[16] = add(e, o);
    out[17] = mul(e, o);
    HVX_VectorPair f = Q6_Wsf_vmpyacc_WsfVhfVhf(s, x, one);
    out[18] = Q6_V_lo_W(f);
    out[19] = Q6_V_hi_W(f);
    z = zero;
    for (unsigned i = 0; i < 128; ++i) __asm__ volatile("%0.hf += vmpy(%1.hf,%1.hf)" : "+v"(z) : "v"(one));
    out[20] = z;
    out[21] = Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_hi_W(q), zero),
                                                   Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_lo_W(q), zero)));
    __asm__ volatile("%0.hf = vadd(%1.hf,%2.hf)" : "=v"(z) : "v"(x), "v"(one));
    out[22] = z;
    __asm__ volatile("%0.hf = vmpy(%1.hf,%2.hf)" : "=v"(z) : "v"(x), "v"(one));
    out[23] = z;
    f = Q6_W_vcombine_VV(zero, zero);
    for (unsigned i = 0; i < 256; ++i) f = Q6_Wsf_vmpyacc_WsfVhfVhf(f, x, one);
    out[24] = Q6_V_lo_W(f);
    out[25] = Q6_V_hi_W(f);
    out[26] = narrow(Q6_V_lo_W(f), Q6_V_hi_W(f));
}
