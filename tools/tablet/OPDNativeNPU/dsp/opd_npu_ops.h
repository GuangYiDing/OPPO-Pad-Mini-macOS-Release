/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Shared OPD2515 DSP / host wire contract. Operator IDs, tensor and graph
 * records adapted from sqlsec/Snapdragon-Hackintosh eaa3489, x1e_npu.h.
 * Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
 * Preserve these field layouts and IDs across targets; no IOKit types here.
 */
#ifndef OPD_NPU_OPS_H
#define OPD_NPU_OPS_H

#include <stdint.h>

#define X1E_NPU_SCALARS_MAKEX(attr, method, in_bufs, out_bufs, in_h, out_h) \
    ((((uint32_t)(attr) & 0x7u) << 29) | (((uint32_t)(method) & 0x1Fu) << 24) | \
     (((uint32_t)(in_bufs) & 0xFFu) << 16) | (((uint32_t)(out_bufs) & 0xFFu) << 8) | \
     (((uint32_t)(in_h) & 0xFu) << 4) | ((uint32_t)(out_h) & 0xFu))

#define X1E_NPU_SCALARS_MAKE(method, in_bufs, out_bufs) \
    X1E_NPU_SCALARS_MAKEX(0u, (method), (in_bufs), (out_bufs), 0u, 0u)

#define X1E_NPU_SKEL_METHOD_ECHO            0u
#define X1E_NPU_SKEL_METHOD_GEMM_FP16       1u
#define X1E_NPU_SKEL_METHOD_GEMM_Q4_0       2u
#define X1E_NPU_SKEL_METHOD_CONV2D_FP16     3u
#define X1E_NPU_SKEL_METHOD_DWCONV3_FP16    4u
#define X1E_NPU_SKEL_METHOD_VECMAT_FP16     5u
#define X1E_NPU_SKEL_METHOD_SYS_INFO        6u
#define X1E_NPU_SKEL_METHOD_PACK_Q4_F16     7u
#define X1E_NPU_SKEL_METHOD_GEMM_INT8_W8A8  8u
#define X1E_NPU_SKEL_METHOD_PREPACK_HMX_F16 9u
#define X1E_NPU_SKEL_METHOD_EXEC_GRAPH      10u
#define X1E_NPU_SKEL_METHOD_PROF_CTRL       11u

#define X1E_NPU_SKEL_METHOD_HVX_ADD         12u

/* One uint32_t command. Only STATS takes an output (OpdNpuStats). */
#define OPD_NPU_METHOD_SESSION             13u
#define OPD_NPU_SESSION_IDLE                0u
#define OPD_NPU_SESSION_ACTIVE              1u
#define OPD_NPU_SESSION_STATS               2u
typedef struct {
    uint32_t backend, dsp_us, hmx_ever, completed;
} OpdNpuStats;

/* PROF_CTRL command 2 keeps its original [count,total_us,us...] layout.
 * Command 3 returns [count,total_us] followed by count OpdNpuOpProfile records. */
#define OPD_NPU_PROFILE_DETAIL 3u
typedef struct {
    uint32_t opcode, backend, us;
} OpdNpuOpProfile;

/* Direct diagnostics only; never an EXEC_GRAPH opcode. EMPTY takes a single
 * uint32_t command and no outputs. Other commands take {kind, threads} and
 * return OpdNpuRate, plus a second output workspace for DDR streaming. */
#define OPD_NPU_METHOD_RAW 14u
enum {
    OPD_NPU_RAW_EMPTY, OPD_NPU_RAW_VTCM_READ, OPD_NPU_RAW_VTCM_WRITE,
    OPD_NPU_RAW_DDR_READ, OPD_NPU_RAW_DDR_WRITE, OPD_NPU_RAW_HVX_FMA, OPD_NPU_RAW_HMX
};
#define OPD_NPU_RAW_DDR_BYTES (24u << 20)
typedef struct {
    uint32_t threads, us, cycles, units, check;
} OpdNpuRate;

#define OPD_NPU_HMX_UNAVAILABLE (-4)
#define OPD_NPU_HVX_UNAVAILABLE (-5)
#define OPD_NPU_VTCM_UNAVAILABLE (-6)
#define OPD_NPU_UNSUPPORTED (-7)
/* A cooperative refusal, not a transport timeout or a failed session. */
#define OPD_NPU_GRAPH_BUDGET (-9)
#define OPD_NPU_ABI_VERSION 0x0001001du
#define OPD_NPU_TAG 0x4f504431u
#define OPD_NPU_BACKEND_NONE 0u
#define OPD_NPU_BACKEND_HVX 1u
#define OPD_NPU_BACKEND_HMX 2u
#define OPD_NPU_BACKEND_SCALAR 3u

/* SYS_INFO: words 0..9 retain the SQLSEC ABI, 10..11 report actual execution.
 * The compiler ISA is distinct from the Root PD's runtime ARCH_VER. */
typedef struct {
    uint32_t target_isa, hvx_units, cycle_delta, resource_status;
    uint32_t vtcm_kib, matrix_flags;
    int32_t hmx_lock_rc;
    uint32_t mhz, abi_version, tag, last_backend, completed;
} OpdNpuSysInfo;

/* W8A8: unsigned, zero-point=0, scale=1. Otherwise quantize FP16 per row. */
#define OPD_NPU_W8A8_A_IS_U8 (1u << 6)

/* GEMM_FP16 / CONV2D flags */
#define X1E_NPU_GEMM_FLAG_TRANSB            (1u << 0)
#define X1E_NPU_GEMM_FLAG_B_PREPACKED       (1u << 1)
#define X1E_NPU_GEMM_FLAG_HAS_BIAS          (1u << 2)
#define X1E_NPU_CONV_FLAG_EXPLICIT_HW       (1u << 2) /* CONV2D: Ho/Wo come from output tensor dims (folded asym pad) */
#define X1E_NPU_GEMM_FLAG_FORCE_HVX         (1u << 3)
#define X1E_NPU_GEMM_FLAG_FORCE_HMX         (1u << 4)
#define X1E_NPU_CONV_FLAG_TILE_ROW          (1u << 4) /* CONV2D: internal HMX_TILE_NC uses H * W_pad row-aligned tiles */
#define X1E_NPU_FLAG_NHWC                   (1u << 5)
/* CONV2D: weights are [Co, Ci_g, KH, KW+1] with a zero tap appended (KW odd, stride_w 1/2), the layout
 * x1e_convt_rowpack_worker packs directly. A skel without the row-buffered pack must not run such plans. */
#define X1E_NPU_CONV_FLAG_KW_PADDED         (1u << 6)
#define X1E_NPU_CONV_FLAG_A_PREPACKED       (1u << 7)
#define X1E_NPU_FLAG_ACT_SHIFT              8u
#define X1E_NPU_FLAG_ACT_MASK               (0xFu << X1E_NPU_FLAG_ACT_SHIFT)
#define X1E_NPU_FLAG_WITH_ACT(act)          (((uint32_t)(act) & 0xFu) << X1E_NPU_FLAG_ACT_SHIFT)
#define X1E_NPU_CONV_FLAG_QF32              (1u << 12)
#define X1E_NPU_CONV_FLAG_IN_TILE_NC        (1u << 13)
#define X1E_NPU_CONV_FLAG_OUT_TILE_NC       (1u << 14)
/* CONV2D 3x3 / stride 1 / pad 1 with A_PREPACKED: weights are in the implicit-GEMM layout (per C_out block
 * [dy][m_tile][k_tile], K = (group, ic, kw) with kw padded to 4). Needs skel ABI >= 0x00010012; an older skel
 * ignores the bit and would read the weights as the im2col layout. */
#define X1E_NPU_CONV_FLAG_IG3               (1u << 15)
/* Graph op `resv` (route-2 cross-layer cascade). Set on the FIRST op of a group
 * [CONV1x1 (PRE)] -> DWCONV3 -> [CONV1x1 (POST)] whose intermediates have exactly one consumer. A skel that
 * understands it runs the group band by band through VTCM and never touches the intermediate tensors;
 * older skels ignore resv and execute the ops one by one, so intermediates must keep real storage. */
#define X1E_NPU_OP_RESV_CASCADE_MASK        0xF000u
#define X1E_NPU_OP_RESV_CASCADE_MAGIC       0xC000u
#define X1E_NPU_OP_RESV_CASCADE_PRE         0x0001u
#define X1E_NPU_OP_RESV_CASCADE_POST        0x0002u

/* Activation op codes */
enum {
    X1E_NPU_ACT_NONE      = 0u,
    X1E_NPU_ACT_RELU      = 1u,
    X1E_NPU_ACT_RELU6     = 2u,
    X1E_NPU_ACT_SILU      = 3u,
    X1E_NPU_ACT_GELU      = 4u,
    X1E_NPU_ACT_SIGMOID   = 5u,
    X1E_NPU_ACT_HARDSWISH = 6u,
    X1E_NPU_ACT_TANH      = 7u,
    X1E_NPU_ACT_NEG       = 8u,
    X1E_NPU_ACT_ABS       = 9u,
    X1E_NPU_ACT_SQRT      = 10u,
    X1E_NPU_ACT_RSQRT     = 11u,
    X1E_NPU_ACT_EXP       = 12u,
};

/* Graph execution ABI (Method 10: EXEC_GRAPH) */
#define X1E_NPU_GRAPH_MAGIC 0x58314752u /* "X1GR" */

enum {
    X1E_NPU_TLOC_EXT_BUF    = 0u, /* pra[ext_idx] + byte_offset */
    X1E_NPU_TLOC_VTCM_ARENA = 1u, /* VTCM tensor arena + byte_offset */
};

enum {
    X1E_NPU_DTYPE_FP16            = 0u,
    X1E_NPU_DTYPE_FP32            = 1u,
    X1E_NPU_DTYPE_INT8            = 2u,
    X1E_NPU_DTYPE_UINT8           = 3u,
    X1E_NPU_DTYPE_HMX_F16_PREPACK = 4u,
    X1E_NPU_DTYPE_INT32           = 5u,
    X1E_NPU_DTYPE_HMX_TILE_NC     = 6u,
};

enum {
    X1E_NPU_GOP_GEMM_F16      = 1u,
    X1E_NPU_GOP_GEMM_W8A8     = 2u,
    X1E_NPU_GOP_CONV2D_F16    = 3u,
    X1E_NPU_GOP_DWCONV3_F16   = 4u,
    X1E_NPU_GOP_BINARY_EW     = 5u,
    X1E_NPU_GOP_UNARY_ACT     = 6u,
    X1E_NPU_GOP_NORM          = 7u,
    X1E_NPU_GOP_SOFTMAX       = 8u,
    X1E_NPU_GOP_POOL          = 9u,
    X1E_NPU_GOP_RESIZE        = 10u,
    X1E_NPU_GOP_CONCAT        = 11u,
    X1E_NPU_GOP_RESHAPE_CPY   = 12u,
    X1E_NPU_GOP_TRANSPOSE     = 13u,
    X1E_NPU_GOP_MATMUL_BATCH  = 14u,
    X1E_NPU_GOP_SLICE         = 15u,
    X1E_NPU_GOP_TILE          = 16u,
    X1E_NPU_GOP_REDUCE        = 17u,
    X1E_NPU_GOP_GATHER        = 18u,
    X1E_NPU_GOP_CMP_SELECT    = 19u,
    X1E_NPU_GOP_PAD           = 20u,
    X1E_NPU_GOP_BGRA8_TO_NCHW_F16 = 21u,
};

enum { X1E_NPU_BIN_ADD = 0u, X1E_NPU_BIN_SUB = 1u, X1E_NPU_BIN_MUL = 2u, X1E_NPU_BIN_DIV = 3u, X1E_NPU_BIN_MIN = 4u, X1E_NPU_BIN_MAX = 5u };
enum { X1E_NPU_NORM_BATCH = 0u, X1E_NPU_NORM_LAYER = 1u, X1E_NPU_NORM_RMS = 2u };
enum { X1E_NPU_POOL_AVG = 0u, X1E_NPU_POOL_MAX = 1u, X1E_NPU_POOL_GLOBAL_AVG = 2u };
enum { X1E_NPU_RED_MAX = 0u, X1E_NPU_RED_SUM = 1u, X1E_NPU_RED_ARGMAX = 2u, X1E_NPU_RED_LOGSUMEXP = 3u, X1E_NPU_RED_MEAN = 4u };
enum { X1E_NPU_CMP_GE = 0u, X1E_NPU_CMP_GT = 1u, X1E_NPU_CMP_LT = 2u, X1E_NPU_CMP_EQ = 3u, X1E_NPU_CMP_SELECT = 4u };
enum { X1E_NPU_PAD_CONST = 0u, X1E_NPU_PAD_REFLECT = 1u, X1E_NPU_PAD_REPLICATE = 2u };

#define X1E_NPU_CPY_FLAG_BPR64_UNPACK 1u /* EXT_BUF (bpr64/compact) -> compact internal */
#define X1E_NPU_CPY_FLAG_BPR64_PACK   2u /* compact internal -> EXT_BUF (bpr64/compact + tail zero) */

#define X1E_NPU_GRAPH_FLAG_PROFILE 0x1u /* hdr->reserved[0] = plan offset of u64 pcycle stamps[n_ops+1] */

/* Diagnostic overrides, mutually exclusive. Default: prefer locked HMX. */
#define OPD_NPU_GRAPH_FORCE_HVX 0x2u
#define OPD_NPU_GRAPH_FORCE_HMX 0x4u

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;       /* X1E_NPU_GRAPH_MAGIC */
    uint32_t version;     /* 1 */
    uint32_t n_tensors;
    uint32_t n_ops;
    uint32_t arena_bytes; /* VTCM arena requested bytes */
    uint32_t flags;
    uint32_t reserved[2];
} x1e_npu_graph_hdr_t; /* 32 bytes */

typedef struct __attribute__((packed, aligned(4))) {
    uint16_t loc;         /* X1E_NPU_TLOC_* */
    uint16_t dtype;       /* X1E_NPU_DTYPE_* */
    uint32_t ext_idx;     /* pra index (1..n_in+n_out-1) if EXT_BUF */
    uint32_t byte_offset; /* offset in EXT_BUF or VTCM_ARENA */
    uint32_t byte_size;   /* total byte size */
    uint32_t dims[4];     /* e.g. [N,C,H,W] or [N,H,W,C] or [B,H,M,N] */
} x1e_npu_graph_tensor_t; /* 32 bytes */

typedef struct __attribute__((packed, aligned(4))) {
    uint16_t opcode;      /* X1E_NPU_GOP_* */
    uint16_t flags;       /* op-specific flags (e.g. transB, NHWC, broadcast) */
    uint16_t act;         /* fused X1E_NPU_ACT_* */
    uint16_t n_inputs;    /* 1..4 */
    uint16_t in[4];       /* tensor IDs (0xFFFF = unused) */
    uint16_t out;         /* output tensor ID */
    uint16_t resv;
    uint32_t p[12];       /* op-specific params (strides, pads, eps bits, etc.) */
} x1e_npu_graph_op_t; /* 68 bytes */


#if defined(__cplusplus)
#define OPD_WIRE_ASSERT static_assert
#else
#define OPD_WIRE_ASSERT _Static_assert
#endif
OPD_WIRE_ASSERT(sizeof(OpdNpuOpProfile) == 12, "Operator timing size");
OPD_WIRE_ASSERT(sizeof(OpdNpuRate) == 20, "Rate size");
OPD_WIRE_ASSERT(sizeof(OpdNpuSysInfo) == 48, "SYS_INFO size");
OPD_WIRE_ASSERT(sizeof(x1e_npu_graph_hdr_t) == 32, "Graph header size");
OPD_WIRE_ASSERT(sizeof(x1e_npu_graph_tensor_t) == 32, "Tensor record size");
OPD_WIRE_ASSERT(sizeof(x1e_npu_graph_op_t) == 68, "Op record size");
#undef OPD_WIRE_ASSERT

#endif
