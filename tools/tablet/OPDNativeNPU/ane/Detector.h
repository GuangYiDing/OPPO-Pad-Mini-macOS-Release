// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Pixel coordinates in the original image. The origin is the top left.
typedef struct {
    uint32_t x, y, width, height;
} OpdTextBox;

// Pass height rows of opaque BGRA8, top to bottom. On failure the box is
// empty. ENOENT means the detector found no text; there is no full-image fallback.
int opd_detect_text(const uint8_t *bgra, uint32_t width, uint32_t height,
                    uint32_t bytesPerRow, OpdTextBox *box);

#ifdef __cplusplus
}
#endif
