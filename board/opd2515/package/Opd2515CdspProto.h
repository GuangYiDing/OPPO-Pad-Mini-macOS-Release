// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2515 AlorP vendor_boot: remoteproc-cdsp@26300000, qcom,smp2p-cdsp.
// PAS IDs from OPPO's qcom_q6v5_pas.c (alor_cdsp_resource).
#pragma once

#include <stdbool.h>
#include <string.h>
#include "qcom/QcomMdt.h"

typedef struct {
    const char *spec;
    uint32_t pas;
    uint64_t base, size;
} OpdCdspImage;

static const OpdCdspImage kCdspMain = {"modem:cdsp", 18, 0x9d700000, 0x01900000};
static const OpdCdspImage kCdspDtb = {"modem:cdsp_dtb", 37, 0x9f000000, 0x00080000};
static const uint16_t kCdspPid = 5, kCdspIn = 94, kCdspOut = 432;
static const uint32_t kCdspClient = 5;

// The ADT is only 4-byte aligned. Do not cast its (base, size) pairs to uint64_t*.
static inline bool opd_cdsp_is_kept(const void *data, size_t bytes, OpdCdspImage region) {
    if (!data || bytes % 16) return false;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t off = 0; off < bytes; off += 16) {
        uint64_t pair[2];
        memcpy(pair, p + off, sizeof(pair));
        // The firmware map groups CVP, CDSP and its DTB in one no-map range.
        // Check containment without allowing an overflowing end address.
        if (pair[0] <= region.base && pair[1] <= UINT64_MAX - pair[0] &&
            region.size <= pair[1] && region.base - pair[0] <= pair[1] - region.size) return true;
    }
    return false;
}

static inline bool opd_cdsp_overlaps(uint64_t base, uint64_t end) {
    return (base < kCdspMain.base + kCdspMain.size && end > kCdspMain.base) ||
           (base < kCdspDtb.base + kCdspDtb.size && end > kCdspDtb.base);
}

// Input is qcom_mdt_parse's result. Check *all* loadable segments before PAS or any copy.
static inline int opd_cdsp_check_image(const QcomMdtImage *mdt, OpdCdspImage region) {
    const QcomMdtSegment *hash = &mdt->segment[mdt->hash];
    if (!hash->file_size || hash->file_size > mdt->file_size - mdt->header_size ||
        (mdt->header_size + hash->file_size != mdt->file_size &&
         hash->file_offset > mdt->file_size - hash->file_size)) return QcomMdtBadHeaders;
    if (mdt->max_address > UINT64_MAX - 0xfff || qcom_mdt_span(mdt) > region.size)
        return QcomMdtOutside;
    for (unsigned i = 0; i < mdt->count; ++i) {
        uint64_t offset;
        if (mdt->segment[i].load &&
            qcom_mdt_place(mdt, i, region.base, region.size, &offset)) return QcomMdtOutside;
    }
    return QcomMdtOk;
}
