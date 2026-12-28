// SPDX-License-Identifier: BSD-2-Clause-Patent
// ANE request/response ABI adapted from sqlsec/Snapdragon-Hackintosh eaa3489,
// tools/stage1-kc/native-cdsp/X1ECdspAbi.h.
// Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
// See tools/tablet/OPDNativeNPU/LICENSE.sqlsec.
#pragma once

#include <stdint.h>

#define OPD_ANE_SERVICE "Opd2515AneBridge"
// Connection types on Opd2515AneBridge only (not H11ANEIn).
enum { OpdAneWorkerLocal = 0, OpdAneWorkerProvider = 1 };
#define X1E_ANE_MAX_STRUCT 3584u

enum {
    X1ECdspMethodAneDequeue  = 8u,
    X1ECdspMethodAneComplete = 9u,
};

struct X1ECdspAneDequeueIn {
    uint32_t timeoutMs;
    uint32_t reserved;
};

struct X1ECdspAneReq {
    uint64_t reqId;
    uint32_t pid;
    uint32_t ucType;
    uint32_t selector;
    uint32_t isAsync;
    uint32_t scalarInCnt;
    uint32_t structInSz;
    uint32_t structOutCap;
    uint32_t reserved;
    uint64_t scalarIn[16];
    uint8_t  structIn[X1E_ANE_MAX_STRUCT];
};

struct X1ECdspAneResp {
    uint64_t reqId;
    int32_t  kr;
    uint32_t sendAsync;
    int32_t  asyncStatus;
    uint32_t asyncRefCnt;
    uint32_t scalarOutCnt;
    uint32_t structOutSz;
    uint64_t scalarOut[16];
    uint64_t asyncRefs[16];
    uint8_t  structOut[X1E_ANE_MAX_STRUCT];
};

#if defined(__cplusplus)
static_assert(sizeof(struct X1ECdspAneReq) <= 4096u, "X1ECdspAneReq exceeds inline IOKit 4KB limit");
static_assert(sizeof(struct X1ECdspAneResp) <= 4096u, "X1ECdspAneResp exceeds inline IOKit 4KB limit");
#else
_Static_assert(sizeof(struct X1ECdspAneReq) <= 4096u, "X1ECdspAneReq exceeds inline IOKit 4KB limit");
_Static_assert(sizeof(struct X1ECdspAneResp) <= 4096u, "X1ECdspAneResp exceeds inline IOKit 4KB limit");
#endif

// Transfer only a surface retained from the submitting task for this live
// selector-2 request. Both directions use the administrator's own buffer.
// A zero-length read returns the capacity without transferring any data.
enum { OpdAneTransfer = 10u, OpdAneRead = 0u, OpdAneWrite = 1u };
#define OPD_ANE_MAX_BYTES (64u << 20)
struct OpdAneTransferIn {
    uint64_t reqId;
    uint32_t surfaceId;
    uint32_t op;
    uint64_t len;
    uint64_t userVa;
};

struct OpdAneTransferOut {
    uint64_t bytesDone;
    uint64_t surfaceCap;
};
