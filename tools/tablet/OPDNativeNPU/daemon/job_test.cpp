// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run against the Mach simulator. Exercise the actual Load remapping and
// graph-job input handed to the portable dispatcher, not a local mask mock.
#include "../client/opd_npu_client.h"
#include "../dsp/graph_job.h"
#include "../dsp/opd_npu_ops.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <initializer_list>
#include <unistd.h>

namespace {
struct Wire {
    x1e_npu_graph_hdr_t h{X1E_NPU_GRAPH_MAGIC, 1, 5, 2, 0, 0, {1u << 4, 1u << 4}};
    x1e_npu_graph_tensor_t t[5]{};
    x1e_npu_graph_op_t op[2]{{3, 0, 0, 2, {0, 1}, 3, 0xc001, {1, 1, 3, 3, 1, 1, 1, 1, 1, 0, 0, 1}},
                             {4, 0, 0, 2, {3, 2}, 4, 0, {1, 3, 3, 1, 1, 3, 3, 1}}};
    explicit Wire(bool scratch) {
        // Put scratch before the constants in client order. FastRPC moves
        // it to argument 4; the unused scratch span at index 5 is dropped.
        const unsigned index[] = {1, scratch ? 3u : 2u, scratch ? 4u : 3u, scratch ? 2u : 4u,
                                  scratch ? 6u : 5u};
        for (unsigned i = 0; i < 5; ++i) {
            unsigned side = i == 1 ? 1 : 3;
            t[i] = {0, 0, index[i], 0, 2 * side * side, {1, 1, side, side}};
        }
    }
};
// This exceeds the 1.5 s computation budget even on a fast host, but
// each individual panel is small. The same client runs normal jobs next.
void checkBudget(opd_npu_client *client) {
    constexpr unsigned side = 512, bytes = side * side * 2, count = 1024;
    struct Slow {
        x1e_npu_graph_hdr_t h{X1E_NPU_GRAPH_MAGIC, 1, 2, count, 0, 0, {}};
        x1e_npu_graph_tensor_t t[2]{{0, 0, 1, 0, bytes, {1, 1, side, side}},
                                     {0, 0, 2, 0, bytes, {1, 1, side, side}}};
        x1e_npu_graph_op_t op[count]{};
    } slow;
    for (auto &op : slow.op) op = {1, 0, 0, 2, {0, 0}, 1, 0, {side, side, side}};
    opd_npu_region r{};
    assert(!opd_npu_client_alloc(client, bytes * 2, &r));
    opd_npu_span spans[] = {{r.id, 0, bytes, OPD_NPU_SPAN_IN}, {r.id, bytes, bytes, OPD_NPU_SPAN_OUT}};
    uint32_t id = 0;
    assert(!opd_npu_client_load(client, &slow, sizeof(slow), spans, 1, 1, &id));
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    assert(opd_npu_client_run(client, id, 5000, nullptr) == ENOTSUP);
    uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
    assert(elapsed >= 1500000000);
    std::printf("PASS: slow graph refused after %.1f ms\n", elapsed / 1e6);
    opd_npu_client_unload(client, id);
    opd_npu_client_free(client, &r);
}
} // namespace

int main() {
    opd_npu_client *client = nullptr;
    assert(!opd_npu_client_open(&client));
    opd_npu_client_info info{};
    for (unsigned i = 0; i < 100; ++i) {
        assert(!opd_npu_client_get_info(client, &info));
        if (info.state == OPD_NPU_READY) break;
        usleep(10000);
    }
    assert(info.simulated && info.state == OPD_NPU_READY && info.module_abi == OPD_NPU_ABI_VERSION);
    checkBudget(client);
    opd_npu_region region{};
    assert(!opd_npu_client_alloc(client, 1024, &region));
    auto *base = static_cast<__fp16 *>(region.ptr);
    for (unsigned i = 0; i < 9; ++i) base[i] = i + 1;
    base[64] = 2;
    base[128 + 4] = 3;
    for (bool scratch : {false, true}) {
        Wire g(scratch);
        auto r = region.id;
        opd_npu_span spans[] = {{r, 0, 18, OPD_NPU_SPAN_IN},      {r, 128, 2, OPD_NPU_SPAN_CONST},
                                {r, 256, 18, OPD_NPU_SPAN_CONST}, {r, 384, 18, OPD_NPU_SPAN_OUT},
                                {r, 512, 18, OPD_NPU_SPAN_OUT},   {r, 512, 18, OPD_NPU_SPAN_OUT}};
        unsigned nin = scratch ? 5 : 3, nout = scratch ? 1 : 2;
        uint32_t id = 0;
        if (scratch) {
            spans[3] = spans[2];
            spans[2] = spans[1];
            spans[1] = {r, 384, 18, OPD_NPU_SPAN_SCRATCH};
            spans[4] = {r, 640, 18, OPD_NPU_SPAN_SCRATCH};
        } else {
            struct {
                Wire plan;
                OpdNpuJobTail forged;
            } bad{g, {1u << 4}};
            assert(opd_npu_client_load(client, &bad, sizeof(bad), spans, nin, nout, &id) == ENOTSUP);
            spans[3].use = OPD_NPU_SPAN_SCRATCH;
            assert(opd_npu_client_load(client, &g, sizeof(g), spans, nin, nout, &id) == EINVAL);
            spans[3].use = OPD_NPU_SPAN_OUT;
        }
        assert(!opd_npu_client_load(client, &g, sizeof(g), spans, nin, nout, &id));
        // A later edit of the caller's plan or span array must have no effect.
        g.op[0].resv = 0;
        spans[scratch ? 1 : 3].use = scratch ? OPD_NPU_SPAN_OUT : OPD_NPU_SPAN_SCRATCH;
        for (unsigned run = 0; run < 2; ++run) {
            for (unsigned i = 0; i < 9; ++i) base[192 + i] = base[256 + i] = -1;
            assert(!opd_npu_client_run(client, id, 1000, nullptr));
            for (unsigned i = 0; i < 9; ++i) {
                assert(base[192 + i] == (scratch ? -1.f : 2.f * (i + 1)));
                assert(base[256 + i] == 6.f * (i + 1));
            }
        }
        opd_npu_client_unload(client, id);
    }
    opd_npu_client_free(client, &region);
    opd_npu_client_close(client);
    std::puts("PASS: Mach Load rejects forged scratch; visible PW/DW outputs and remapped scratch cascade, "
              "cold and warm");
}
