// SPDX-License-Identifier: BSD-2-Clause-Patent
// Byte-level fixtures use Qualcomm apps_std / adsp_listener_next2 framing.
// These tests never connect to IOKit and do not stand in for DSP execution.
#include "NpuWire.h"
#include "daemon/Transport.h"
#include "daemon/LogLimits.h"
#include "daemon/JobInput.h"
#include <cassert>
#include <cstdio>

using namespace opd_npu;

// OPD2515 shell QAIC stubs: fopen_with_env_fd (selector 36) and
// fopen_with_env (method 19). This reproduces the 102-byte t4 request
// from the stub's scalar counts, literal strings and the loader error path.
static void testLoader() {
    const uint8_t data[] = {0x7f, 'E', 'L', 'F'};
    const File files[] = {{"libopd_npu_skel.so", data, sizeof(data)}};
    FileService service(files, 1);
    uint8_t wire[102]{}, out[128]{};
    auto word = [&](unsigned at, uint32_t v) { memcpy(wire + at, &v, 4); };
    word(0, 20);
    word(8, 36);
    word(12, 18);
    word(16, 2);
    word(20, 21);
    word(24, 2);
    word(28, 18);
    memcpy(wire + 32, "ADSP_LIBRARY_PATH", 18);
    word(50, 2);
    memcpy(wire + 56, ";", 2);
    word(58, 21);
    memcpy(wire + 64, "./libopd_npu_skel.so", 21);
    word(85, 2);
    memcpy(wire + 96, "r", 2);
    word(98, 8);
    uint32_t n = 0;
    auto invoke = [&](uint32_t sc) {
        return service.dispatch(1, sc, wire, sizeof(wire), out, sizeof(out), n);
    };
    assert(invoke(0x1f050100) == 0x14 && !n); // request the stream fallback, never invent a DMA fd
    word(8, 33);
    assert(invoke(0x1f050100) == Unsupported && !n);
    word(8, 36);
    wire[96] = 'w';
    assert(invoke(0x1f050100) == Unsupported && !n);
    wire[96] = 'r';
    word(20, 99);
    assert(invoke(0x1f050100) == BadArgs && !n);
    word(0, 16);
    word(8, 18);
    word(12, 2);
    word(16, 21);
    word(20, 2);
    word(24, 18);
    word(98, 4);
    assert(invoke(0x13050100) == Success && n == 12 && out[8] == 1);
    uint8_t read[] = {8,0,0,0, 0,0,0,0, 1,0,0,0, 4,0,0,0};
    assert(service.dispatch(1, 0x4010200, read, sizeof(read), out, sizeof(out), n) == Success);
    assert(n == 28 && !memcmp(out + 24, data, sizeof(data)));
    memcpy(wire + 64, "../", 3);
    assert(invoke(0x13050100) == NotFound && !n);
    memcpy(wire + 64, "././", 4);
    assert(invoke(0x13050100) == NotFound && !n);
}

static void testLogLimits() {
    npud::LogLimits log{};
    for (int session = 0; session < 2; ++session) {
        log.beginSession();
        for (int i = 0; i < 448; ++i) {
            assert(log.firstMode(true) == (i == 0));
            assert(log.firstMode(false) == (i == 0));
            assert(log.call.allow({OPD_NPU_DSP, -1}) == (!session && i < 10));
            assert(log.call.allow({OPD_NPU_DSP, -2}) == (!session && i < 10));
        }
    }
    assert(log.call.allow({OPD_NPU_IOKIT, -1}));
    assert(log.release.allow({OPD_NPU_DSP, -1}));
    std::puts("PASS: one direct/copy log per session and ten occurrences per error, including interleaved errors");
}

static void testGraphJob() {
    // FastRPC order: plan, input, constant, scratch, two actual outputs.
    opd_npu_span spans[] = {{1, 0, 128, OPD_NPU_SPAN_IN}, {1, 128, 128, OPD_NPU_SPAN_CONST},
                            {1, 256, 128, OPD_NPU_SPAN_SCRATCH}, {1, 384, 128, OPD_NPU_SPAN_OUT},
                            {1, 512, 128, OPD_NPU_SPAN_OUT}};
    std::vector<uint8_t> plan(sizeof(x1e_npu_graph_hdr_t), 0xff);
    auto sealed = plan;
    assert(npud::sealJob(sealed, spans, 3, 3, 2));
    // The public plan (including both reserved words) is not the mask.
    assert(sealed.size() == plan.size() + sizeof(OpdNpuJobTail));
    assert(!memcmp(sealed.data(), plan.data(), plan.size()));
    spans[3].use = OPD_NPU_SPAN_SCRATCH;
    assert(!npud::sealJob(plan, spans, 3, 3, 2)); // mislabeled real output
    spans[3].use = OPD_NPU_SPAN_OUT;
    spans[2].use = OPD_NPU_SPAN_OUT;
    assert(!npud::sealJob(plan, spans, 3, 3, 2)); // never infer scratch by position alone
    OpdNpuJobTail tail{};
    memcpy(&tail, sealed.data() + plan.size(), sizeof(tail));
    assert(tail.scratchMask == (1u << 3)); // subsequent mutations cannot affect the sealed input
    assert(npud::sealJob(plan, spans, 3, 3, 3));
    memcpy(&tail, plan.data() + sizeof(x1e_npu_graph_hdr_t), sizeof(tail));
    assert(!tail.scratchMask);
    std::puts("PASS: method 15 uses private scratch spans and refuses a scratch bit on a real output");
}

int main() {
    OpdNpuInfo link{};
    assert(linkPaused(link));
    link.poisoned = 1;
    assert(!linkPaused(link));
    link = {};
    link.linked = 1;
    assert(!linkPaused(link));
    for (int code = -9; code < 0; ++code)
        assert(listenerFailure({OPD_NPU_DSP, code}).domain == OPD_NPU_PROTOCOL);
    assert(listenerFailure({OPD_NPU_IOKIT, 42}).domain == OPD_NPU_IOKIT);
    assert(graphRefused(OPD_NPU_GRAPH_BUDGET) && graphRefused(OPD_NPU_UNSUPPORTED));
    assert(!graphRefused(-8) && !graphRefused(OPD_NPU_VTCM_UNAVAILABLE));
    testGraphJob();
    testLogLimits();
    OpdNpuSysInfo sys{};
    sys.tag = OPD_NPU_TAG;
    sys.abi_version = 0x0001001c; // previous daemon treats budget refusal as transport failure
    assert(!checkModule(sys, OPD_NPU_ABI_VERSION));
    sys.abi_version = OPD_NPU_ABI_VERSION;
    assert(checkModule(sys, OPD_NPU_ABI_VERSION));
    assert(!checkModule(sys, 0x0001001b)); // daemon linked with a different runtime
    sys.tag = 0;
    assert(!checkModule(sys, OPD_NPU_ABI_VERSION));
    testLoader();
    uint8_t b = 0;
    OpdNpuInvokeIn job{};
    const opd_npu_input in[] = {{&b, 3}, {&b, 129}};
    const opd_npu_output out[] = {{&b, 256}};
    assert(layout(job, in, 2, out, 1));
    assert(job.args[0].offset == 0 && job.args[1].offset == 128 && job.args[2].offset == 384);
    assert(!layout(job, in, UINT32_MAX, out, 1));
    assert(!layout(job, nullptr, 1, out, 1));
    const opd_npu_input tooLarge{&b, SIZE_MAX};
    assert(!layout(job, &tooLarge, 1, nullptr, 0));
    const opd_npu_input full{&b, 62u << 20};
    assert(layout(job, &full, 1, nullptr, 0));
    assert(!layout(job, &full, 1, out, 1));
    assert(kReturnBody + kReturnCapacity == 64u << 20);

    uint8_t elf[52] = {0x7f, 'E', 'L', 'F', 1, 1, 1};
    elf[16] = 3;
    elf[18] = 164;
    assert(isHexagonElf(elf, sizeof(elf), false));
    assert(!isHexagonElf(elf, sizeof(elf) - 1, false));
    elf[18] = 183; // AArch64 host stub
    assert(!isHexagonElf(elf, sizeof(elf), false));

    const uint8_t contents[] = {'D', 'S', 'P'};
    const File files[] = {{"lib.so", contents, 3}};
    FileService service(files, 1);
    uint8_t reply[96]{};
    uint32_t n = 0;
    const uint8_t ctl[] = {
        8,0,0,0, 0,0,0,0, 9,0,0,0, 4,0,0,0,
        9,0,0,0, 0,0,0,0, 'a','p','p','s','_','s','t','d',0
    };
    assert(service.dispatch(0, 0x20200, ctl, sizeof(ctl), reply, sizeof(reply), n) == Success);
    assert(n == 28 && reply[0] == 8 && reply[8] == 1 && reply[16] == 4);
    uint8_t open[] = {
        8,0,0,0, 0,0,0,0, 7,0,0,0, 3,0,0,0,
        7,0,0,0, 0,0,0,0, 'l','i','b','.','s','o',0,
        3,0,0,0, 0,0,0,0,0, 'r','b',0
    };
    assert(service.dispatch(1, 0x30100, open, sizeof(open) - 1, reply, sizeof(reply), n) == BadArgs && !n);
    open[40] = 'w';
    assert(service.dispatch(1, 0x30100, open, sizeof(open), reply, sizeof(reply), n) == Unsupported);
    open[40] = 'r';
    memcpy(open + 24, "../lib", 6);
    assert(service.dispatch(1, 0x30100, open, sizeof(open), reply, sizeof(reply), n) == NotFound);
    memcpy(open + 24, "lib.so", 6);
    assert(service.dispatch(1, 0x30100, open, sizeof(open), reply, sizeof(reply), n) == Success);
    assert(n == 12 && reply[0] == 4 && reply[8] == 1);
    uint8_t read[] = {8,0,0,0, 0,0,0,0, 1,0,0,0, 255,255,255,255};
    assert(service.dispatch(1, 0x4010200, read, sizeof(read), reply, sizeof(reply), n) == NoSpace && !n);
    memset(read + 12, 0, 4);
    read[12] = 4;
    assert(service.dispatch(1, 0x4010200, read, sizeof(read), reply, sizeof(reply), n) == Success);
    assert(n == 28 && reply[8] == 3 && reply[12] == 1 && reply[16] == 4);
    assert(!memcmp(reply + 24, "DSP\0", 4));
    assert(service.dispatch(1, 0x3010000, read, sizeof(read), reply, sizeof(reply), n) == Success && !n);
    assert(service.dispatch(1, 0x4010200, read, sizeof(read), reply, sizeof(reply), n) == Failed && !n);
    std::puts("PASS: NativeNPU arena bounds, reverse framing, isolated file reads and rejected paths");
}
