// SPDX-License-Identifier: BSD-2-Clause-Patent
// The panel's brightness compensation (Opd2515PanelEffect.h). Expected values: read under the stock Android of an OPD2515 (write_panel_reg, two
// times), not taken from the packet. The answers are written down by hand from MIPI DSI: data type, data or word count, ECC; long: payload, checksum.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include "Opd2515PanelEffect.h"

using namespace opd2515_panel;
static int failed = 0;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failed = 1; } } while (0)

// The controller: a FIFO of 16 bytes, new bytes come in at the bottom.
static uint32_t store(const std::vector<uint8_t> &sent, uint32_t (&word)[4]) {
    uint8_t fifo[16] = {};
    for (uint8_t b : sent) { memmove(fifo, fifo + 1, 15); fifo[15] = b; }
    for (int i = 0; i < 4; ++i)
        word[3 - i] = static_cast<uint32_t>(fifo[4 * i]) << 24 | static_cast<uint32_t>(fifo[4 * i + 1]) << 16 | static_cast<uint32_t>(fifo[4 * i + 2]) << 8 | fifo[4 * i + 3];
    return static_cast<uint32_t>(sent.size());
}

int main() {
    // page 8, register 0xc1, bytes 0x00..0x22 under Android; 0x16..0x1f are not written by the packet
    static const uint8_t android[0x23] = {0x8e, 0xd4, 0xee, 0xd4, 0xd4, 0xee, 0xd4, 0xd4, 0xee, 0xd4, 0xd4, 0xee, 0xd4, 0xd4, 0xee, 0xd4, 0xd4, 0xcc, 0x31, 0x31,
                                          0x0e, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x0f, 0x00, 0xff};
    bool written[0x23] = {};
    Record r = {};
    for (uint32_t i = 0u; i < 4u; ++i) {
        CHECK(record(kEffect[1], i, &r) && r.page == 8u && r.reg == 0xc1u && r.off + r.n <= sizeof(android));
        for (uint32_t k = 0u; k < r.n && r.off + k < sizeof(android); ++k) {
            CHECK(r.value[k] == android[r.off + k]);
            written[r.off + k] = true;
        }
    }
    for (uint32_t k = 0u; k < sizeof(android); ++k) CHECK(written[k] == (k <= 0x15u || k >= 0x20u));
    CHECK(record(kEffect[1], 4u, &r) && r.page == 0u && r.reg == 0xb0u && r.off == 0x78u && r.n == 1u && r.value[0] == 0x17u);
    CHECK(!record(kEffect[1], 5u, &r));
    // the head is the one of every packed command of the panel's device tree, and its length counts what follows
    static const uint8_t head[kHead] = {0xa9, 0x01, 0x00, 0xa2, 0x00, 0x3a, 0x03};
    CHECK(memcmp(kEffect[0], head, kHead) == 0 && memcmp(kEffect[1], head, kHead) == 0 && head[5] == kEffectBytes - kHead);
    // table 0 is what was read under macOS before the packet was ever sent
    static const uint8_t before[0x23] = {0x8e, 0x33, 0xee, 0x33, 0x33, 0xee, 0x33, 0x33, 0xee, 0x33, 0x33, 0xee, 0x33, 0x33, 0xee, 0x33, 0x33, 0xbb, 0xac, 0xac,
                                         0x0e, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x0f, 0xcd, 0xff};
    for (uint32_t i = 0u; i < 4u; ++i) {
        CHECK(record(kEffect[0], i, &r));
        for (uint32_t k = 0u; k < r.n; ++k) CHECK(r.value[k] == before[r.off + k]);
    }
    CHECK(record(kEffect[0], 4u, &r) && r.value[0] == 0x17u);
    // both tables write the same places
    for (uint32_t i = 0u; i < kRecords; ++i) {
        Record a = {}, b = {};
        CHECK(record(kEffect[0], i, &a) && record(kEffect[1], i, &b) && a.page == b.page && a.reg == b.reg && a.off == b.off && a.n == b.n);
    }
    // damaged: the last byte before the first one, more than eight, past the end
    uint8_t bad[kEffectBytes];
    memcpy(bad, kEffect[1], sizeof(bad)); bad[kHead + 3u] = 9u; CHECK(!record(bad, 0u, &r));
    memcpy(bad, kEffect[1], sizeof(bad)); bad[kHead] = 1u; CHECK(!record(bad, 0u, &r));   // not the chip's own pages
    memcpy(bad, kEffect[1], sizeof(bad)); bad[kHead + 4u] = 8u; CHECK(!record(bad, 0u, &r));
    memcpy(bad, kEffect[1], sizeof(bad)); bad[kHead + 4u * kRecord + 4u] = 0x79u; CHECK(!record(bad, 4u, &r));

    // packets: two bytes in the header, more behind it, the last word filled up with zeros
    uint32_t w[kWords];
    const uint8_t two[2] = {0x6f, 0x20}, six[6] = {0xf0, 0x55, 0xaa, 0x52, 0x08, 0x08};
    CHECK(packet(two, 2u, w) == 1u && w[0] == 0x8015206fu);
    memset(w, 0xff, sizeof(w));
    CHECK(packet(six, 6u, w) == 3u && w[0] == 0xc0390006u && w[1] == 0x52aa55f0u && w[2] == 0x00000808u);
    memset(w, 0xff, sizeof(w));
    CHECK(packet(kEffect[1], kEffectBytes, w) == kWords && w[0] == 0xc0390041u && w[1] == 0xa20001a9u && w[kWords - 1u] == 0x00000017u);
    CHECK(packet(two, 1u, w) == 0u && packet(kEffect[1], kEffectBytes + 1u, w) == 0u);

    // answers of one byte, two and eight
    uint32_t in[4];
    uint8_t out[8] = {};
    uint32_t n = store({0x21, 0x9c, 0x00, 0x1f}, in);
    CHECK(answer(in, n, 1u, out) == 1u && out[0] == 0x9cu && answer(in, n, 2u, out) == 0u);
    n = store({0x21, 0x9c, 0x00, 0x1f, 0x02, 0x04, 0x00, 0x10}, in);   // an error report behind it: not taken for an answer
    CHECK(answer(in, n, 1u, out) == 0u);
    n = store({0x22, 0x0d, 0xbb, 0x05}, in);
    CHECK(answer(in, n, 2u, out) == 2u && out[0] == 0x0du && out[1] == 0xbbu);
    n = store({0x1c, 0x08, 0x00, 0x2a, 1, 2, 3, 4, 5, 6, 7, 8, 0xaa, 0x55}, in);
    CHECK(answer(in, n, 8u, out) == 8u && out[0] == 1u && out[7] == 8u);
    // nothing came, an error report only, less than asked for, more than can be asked for
    n = store({}, in);
    CHECK(answer(in, n, 1u, out) == 0u);
    n = store({0x02, 0x04, 0x00, 0x10}, in);
    CHECK(answer(in, n, 1u, out) == 0u);
    n = store({0x1c, 0x03, 0x00, 0x2a, 0x11, 0x22, 0x33, 0xaa, 0x55}, in);
    CHECK(answer(in, n, 3u, out) == 3u && out[2] == 0x33u);
    CHECK(answer(in, n, 4u, out) == 0u && answer(in, n, 9u, out) == 0u && answer(in, n, 0u, out) == 0u);
    if (!failed) printf("panel_effect: ok\n");
    return failed;
}
