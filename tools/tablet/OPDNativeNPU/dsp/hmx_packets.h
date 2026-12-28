/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * FP16 matrix packet primitives adapted from sqlsec/Snapdragon-Hackintosh
 * eaa3489, tools/cdsp-npu/npu_hmx.h. Copyright (c) 2026 sqlsec and the
 * Snapdragon Hackintosh contributors. Instruction layout: QEMU Hexagon
 * encode_ext.def. Tile layout follows ggml-hexagon and htp-ops-lib
 * (Copyright (c) 2024-2026 The ggml authors / haozixu, MIT).
 * The caller must hold a matrix resource lock. No implicit HMX dispatch.
 */
#pragma once
static inline void hmx_clracc_f16(void) {
    /* M8_mxclracc_hf: 10100110111-----110-------010011 = 0xA6E0C013 */
    __asm__ volatile(".word 0xA6E0C013\n" ::: "memory");
}

static inline void hmx_set_bias_vtcm(const void *scales_256b_aligned) {
    /* M8_mxmem2_bias (s=r0, PP=11): 0x920003FE | (0<<16) | 0xC000 = 0x9200C3FE */
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)scales_256b_aligned;
    __asm__ volatile(".word 0x9200C3FE\n" :: "r"(r0) : "memory");
}

/*
 * FP16 32x32 tile dot-product packet:
 *   { activation.hf = mxmem(r0, r2):deep; weight.hf = mxmem(r1, r2) }
 *   word0 (s=r0, t=r2, PP=01): M8_mxmem_sm_act_hf  = 0x920000E2 | 0x4000 | (2<<8) = 0x920042E2
 *   word1 (s=r1, t=r2, PP=11): M8_mxmem_wei_hf     = 0x920020EF | (1<<16) | 0xC000 | (2<<8) = 0x9201E2EF
 */
static inline void hmx_load_mpy_deep_f16(const void *act_vtcm, const void *wt_vtcm, uint32_t range_bytes_m1) {
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)act_vtcm;
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)wt_vtcm;
    register uint32_t r2 __asm__("r2") = range_bytes_m1;
    __asm__ volatile(".word 0x920042E2\n\t.word 0x9201E2EF\n"
                     :: "r"(r0), "r"(r1), "r"(r2) : "memory");
}

/* Store FP16 accumulator to VTCM: mxmem(r0, r1):after.hf = acc (s=r0, t=r1, PP=11) */
static inline void hmx_store_after_f16(void *out_vtcm, uint32_t scale_reg) {
    /* M8_mxcvtr_sat_hf: 0xA6E02004 | 0xC000 | (1<<8) = 0xA6E0E104 */
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)out_vtcm;
    register uint32_t r1 __asm__("r1") = scale_reg;
    __asm__ volatile(".word 0xA6E0E104\n" :: "r"(r0), "r"(r1) : "memory");
}

static inline void hmx_init_scales_1_0(void *scales_vtcm) {
    HVX_Vector *pv = (HVX_Vector *)scales_vtcm;
    pv[0] = Q6_V_vsplat_R(0x3c00); /* scale=1.0f16, bias=0.0f16 for all 32 cols */
    pv[1] = Q6_V_vzero();
}
