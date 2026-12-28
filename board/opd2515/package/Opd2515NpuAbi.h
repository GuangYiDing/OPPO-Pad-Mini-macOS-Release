// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2515 NativeNPU. Struct-only IOKit calls, one owner and one DSP User PD.
// No user pointers, raw physical addresses or selectable stream IDs in the ABI.
#pragma once
#include <stdint.h>

#define OPD_NPU_SERVICE "Opd2515Npu"
#define OPD_NPU_ABI 2u
#define OPD_NPU_ARENA_BYTES (64u << 20)
#define OPD_NPU_MAX_SHELL (5u << 20) // OPPO fastrpc_shared.h: INIT_FILELEN_MAX
#define OPD_NPU_MAX_ARGS 16u
#define OPD_NPU_MEMORY 0u

enum {
    OpdNpuGetInfo = 0x20,  // no input -> OpdNpuInfo
    OpdNpuCreate,       // OpdNpuCreateIn -> OpdNpuResult (shell at arena offset 0)
    OpdNpuInvoke,       // OpdNpuInvokeIn -> OpdNpuResult
    OpdNpuStart,        // no input -> OpdNpuInfo; queues a cold start on rproc
    OpdNpuRelease,      // no input -> OpdNpuResult (interrupts listener)
    OpdNpuInvokeTail,   // OpdNpuInvokeTailIn -> OpdNpuResult (one extra graph output)
};

typedef struct {
    uint32_t abi, arenaBytes, linked, created;
    uint32_t arch, hvx128, vtcmPage, vtcmCount, hmxDepth, hmxSpatial;
    uint32_t clientId, poisoned;
    uint32_t starting, coherent, submitted, completed, timedOut, cancelled;
} OpdNpuInfo;

typedef struct {
    uint32_t abi, shellBytes;
} OpdNpuCreateIn;

// All nonempty buffers use 128-byte aligned offsets in the mapped arena.
// The shell occupies [0,shellBytes) until Create returns. No handle arguments.
typedef struct {
    uint32_t offset, bytes;
} OpdNpuArg;

typedef struct {
    uint32_t handle, sc, timeoutMs, listener; // listener=1 only for listener RPCs (handle 3 or 7)
    OpdNpuArg args[OPD_NPU_MAX_ARGS];
    // Otherwise infer input/output from sc. Set these only after the initial clean.
    uint32_t constantMask, scratchMask;
} OpdNpuInvokeIn;

// Keep the existing 16-argument selector and layout. Only a full graph
// needs a seventeenth descriptor for its private statistics output.
typedef struct {
    OpdNpuInvokeIn invoke;
    OpdNpuArg tail;
} OpdNpuInvokeTailIn;

typedef struct {
    int32_t dspRet;
    uint32_t clientId, submitUs, wakeUs;
} OpdNpuResult;
