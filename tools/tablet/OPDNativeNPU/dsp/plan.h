// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "opd_internal.h"

typedef x1e_npu_graph_op_t Op;
typedef x1e_npu_graph_hdr_t Header;
typedef x1e_npu_graph_tensor_t Tensor;
typedef struct {
    Buffer buf;
    uint32_t dims[4], count;
    uint32_t tilePitch; // producer row stride in spatial positions, not bytes
    uint16_t type, ext;
    bool ready, writable;
} View;
typedef struct {
    Header hdr;
    View views[MAX_GRAPH_TENSORS];
    Op ops[MAX_GRAPH_OPS];
} Plan;

int readPlanHeader(Header *h, Buffer input);
int resolvePlan(Plan *plan, Arg *args, uint32_t nin, uint32_t nout, Buffer arena);
int auxiliaryOp(const Op *op, const View *const src[4], const View *dst, uint32_t *backend);
