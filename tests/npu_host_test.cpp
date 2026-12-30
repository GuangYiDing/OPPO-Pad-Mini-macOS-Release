// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent protocol vectors from OPPO sm8845_b_16.0_pad_mini:
// dsp-kernel/dsp/fastrpc{.c,_shared.h} create_process / get_args /
// release_current_dsp_process and AlorP unsigned compute-cb@8.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "Opd2515NpuProto.h"

using namespace opd_npu;

static uint64_t word(const uint8_t *p) {
    uint64_t value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

static void testCreate() {
    uint8_t page[4096];
    constexpr uint64_t control = 0x0800000030002000ULL;
    constexpr uint64_t shell = 0x0800000032400000ULL;
    constexpr uint64_t heap = 0x0800000030200000ULL;
    const auto create = packCreate(page, control, shell, 0x1061, heap, 0x2000000, 100, 1);
    assert(create.ctx == 0x10101 && create.pid == 0 && create.handle == 1);
    assert(create.sc == 0x07040000 && create.addr == control && create.size == 4096);
    assert(word(page) == control + 768 && word(page + 8) == 24);
    const uint32_t header[] = {100, 8, 0x1061, 1, 8, 0};
    assert(!std::memcmp(page + 768, header, sizeof(header)));
    assert(!std::memcmp(page + 896, "opd-npu", 8));
    assert(word(page + 32) == shell && word(page + 40) == 0x1061);
    assert(word(page + 64 + 16) == 0x200000001ULL);
    assert(word(page + 96 + 32) == shell && word(page + 96 + 40) == 8192);
    assert(word(page + 1024) == heap && word(page + 1032) == 0x2000000);
    const auto release = packRelease(page, control + 4096, 100, 2);
    assert(release.ctx == 0x20101 && release.pid == 100 && release.sc == 0x01010000);
    assert(rdLe32(page + 640) == 100 && word(page + 24) == control + 4096);
    assert(word(page + 768) == 0);
}

static void testInvoke() {
    constexpr uint64_t arena = 0x0800000032400000ULL;
    constexpr uint64_t control = 0x0800000030000000ULL;
    uint8_t page[4096];
    OpdNpuInvokeIn in = {};
    in.handle = 11;
    in.sc = 0x0c020100;
    in.timeoutMs = 15000;
    in.args[0] = {3968, 256};
    in.args[1] = {8192, 256};
    in.args[2] = {(64u << 20) - 256u, 256};
    assert(validInvoke(in));
    assert(OPD_NPU_ABI == 2 && OpdNpuGetInfo > 3);
    assert(needsSync(in, 0, false) && !needsSync(in, 0, true) && needsSync(in, 2, true));
    in.constantMask = 2;
    in.scratchMask = 4;
    assert(validInvoke(in) && !needsSync(in, 1, false) && !needsSync(in, 2, true));
    in.constantMask = 4;
    assert(!validInvoke(in));
    in.constantMask = 0;
    in.scratchMask = 1;
    assert(!validInvoke(in));
    in.scratchMask = 0;
    const auto msg = packInvoke(page, control, arena, 100, 7, in);
    assert(msg.ctx == 0x70081 && msg.pid == 100 && msg.handle == 11 && msg.sc == 0x0c020100);
    assert(word(page) == arena + 3968 && word(page + 8) == 256);
    assert(word(page + 72) == arena && word(page + 80) == 8192);
    assert(word(page + 104) == arena + (64u << 20) - 4096 && word(page + 112) == 4096);
    in.args[2].bytes++;
    assert(!validInvoke(in));
    in.args[2] = {0xfffff000u, 0x2000u};
    assert(!validInvoke(in));
    in.args[2] = {1, 128};
    assert(!validInvoke(in));
    in.args[2] = {};
    in.sc = 0x10001;
    assert(!validInvoke(in)); // handles unsupported
    in.sc = 0x100100;
    assert(!validInvoke(in)); // 16 inputs + one output
    in.sc = 0x0f0f0200; // method 15, plan + 14 inputs, result + private stats
    OpdNpuArg tail{0, 16};
    assert(!validInvoke(in) && validInvoke(in, &tail));
    const auto job = packInvoke(page, control, arena, 100, 9, in, &tail);
    assert(job.sc == 0x0f0f0200 && word(page + 16 * 16) == arena && word(page + 16 * 16 + 8) == 16);
    assert(needsSync(in, 16, true));
    in.scratchMask = 1u << 16;
    assert(!validInvoke(in, &tail));
    in.scratchMask = 0;
    tail.offset = OPD_NPU_ARENA_BYTES;
    assert(!validInvoke(in, &tail));
    tail.offset = 0;
    in.sc = 0x0f0f0100;
    assert(!validInvoke(in, &tail));
    assert(!expiredBeforeSend(0, 15) && !expiredBeforeSend(15, 14));
    assert(expiredBeforeSend(15, 15) && expiredBeforeSend(15, 16));
    in.sc = 0x10100;
    in.handle = 2;
    assert(!validInvoke(in));
    in.handle = 1;
    assert(!validInvoke(in));
    in.handle = 7;
    in.sc = 0x06020200;
    assert(!validInvoke(in));
    in.listener = 1;
    in.timeoutMs = 0;
    assert(validInvoke(in));
    const auto listener = packInvoke(page, control + 4096, arena, 100, 8, in);
    assert(listener.ctx == 0x800c1 && listener.tid != msg.tid);
    assert(replyLane(listener.ctx) == Listener && replyLane(msg.ctx) == Foreground);
    assert(replyLane(0x10040) == LaneCount && replyLane(0) == LaneCount);
    assert(replyLane(0x20101) == Lifecycle);
    in.handle = 11;
    assert(!validInvoke(in));
}

static void testListenerStartup() {
    constexpr uint64_t arena = 0x0800000032400000ULL;
    constexpr uint64_t slot = 0x0800000030001000ULL;
    uint8_t page[4096];
    OpdNpuInvokeIn req{};
    req.listener = 1;
    for (unsigned handle : {7u, 3u}) {
        req.handle = handle;
        req.sc = (handle == 7 ? 5u : 3u) << 24;
        assert(validInvoke(req));
        auto init = packInvoke(page, slot, arena, 100, 1, req);
        assert(init.addr == slot && init.size == 4096 && init.handle == handle && !word(page));
        req.sc = (handle == 7 ? 0x06020200 : 0x04020200);
        req.args[0] = {62u << 20, 16};
        req.args[1] = {}; // no payload in the first reverse reply
        req.args[2] = {(62u << 20) + 128, 16};
        req.args[3] = {(62u << 20) + 256, 65536};
        assert(validInvoke(req));
        auto next = packInvoke(page, slot, arena, 100, 2, req);
        assert(next.addr == slot && next.size == 4096 && next.sc == req.sc);
        assert(word(page + 16) == 0 && word(page + 112) == 0);
        assert(word(page + 144) == arena + (62u << 20) && word(page + 152) == 17u * 4096);
    }
    req = {};
    req.handle = 11;
    req.sc = 0x0e010100; // direct-only method 14
    req.timeoutMs = 15000;
    req.args[0] = {0, 8};
    req.args[1] = {128, 32};
    assert(validInvoke(req));
}

static void testElf() {
    uint8_t header[84] = {0x7f, 'E', 'L', 'F', 1, 1, 1};
    header[16] = 2;
    header[18] = 164;
    header[28] = 52;
    header[42] = 32;
    header[44] = 1;
    assert(shellHeader(header, sizeof(header)));
    header[16] = 1;
    assert(!shellHeader(header, sizeof(header)));
    header[16] = 3;
    assert(shellHeader(header, sizeof(header)));
    assert(!shellHeader(header, 83));
    header[18] = 183;
    assert(!shellHeader(header, sizeof(header)));
    header[18] = 164;
    header[31] = 255;
    assert(!shellHeader(header, sizeof(header)));
}

int main() {
    assert(graphCall(Foreground, 10u << 24) && graphCall(Foreground, 15u << 24));
    assert(!graphCall(Foreground, 1u << 24) && !graphCall(Listener, 10u << 24));
    testCreate();
    testInvoke();
    testListenerStartup();
    testElf();
    std::puts("PASS: CDSP User PD lifetime, reverse listener routing, SMQ ranges and shell validation");
}
