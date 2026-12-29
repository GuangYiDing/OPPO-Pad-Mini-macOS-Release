// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent vectors: AlorP compute-cb@1 and OPPO dsp-kernel/dsp/{fastrpc.c,
// fastrpc_shared.h}: get_info_from_dsp, get_args, getpd_msgidx, invoke_send.
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <cstring>
#include "Opd2515CdspRpc.h"
#include "Opd2515NpuReserve.h"

using namespace opd2515_cdsp;

int main() {
    // AlorP census. ID0 bit 8 moves VALID from SMR to S2CR.
    assert(opd_npu::standardStreams(0x4c017e80, 0x60000050));
    assert(!opd_npu::standardStreams(0x4c017f80, 0x60000050));
    assert(!opd_npu::standardStreams(0x4c017e80, 0x6000004f));
    assert(kStream == 0x0c01 && kActlr == 0x303);
    assert(!matchesStream(0xc01) && !matchesStream(0x80801003));
    assert(matchesStream(0x80000c01) && matchesStream(0x80200c21));
    assert(!matchesStream(0x80000c02));

    // Three 4 KiB tables: only the fourth page is accessible to the DSP.
    uint32_t cb[16] = {};
    cb[1] = 0x303; cb[4] = 0x38002; cb[8] = 0x80000000; cb[9] = 0xb0009;
    cb[12] = 0x803520; cb[14] = 0xf404ff44;
    auto live = [&] { return rootContext(0x980000000ULL, 11, [&](unsigned off) { return cb[off / 4]; }); };
    assert(live());
    for (auto i : {1,4,8,9,12,14,15}) {
        cb[i] ^= 1;
        assert(!live());
        cb[i] ^= 1;
    }
    uint64_t tables[1536] = {};
    assert(!mapRpcPage(tables, 1) && !mapRpcPage(tables, 1ULL << 40));
    assert(mapRpcPage(tables, 0x980000000ULL));
    assert(tables[0] == 0x980001003ULL && tables[512 + 128] == 0x980002003ULL);
    assert(tables[1024] == 0x60000980003f47ULL);
    unsigned present = 0;
    for (uint64_t pte : tables) present += (pte & 1u);
    assert(present == 3);

    alignas(16) uint8_t page[4096];
    RpcMessage msg = pack(page, Method::Attach, 1);
    assert(msg.pid == 0 && msg.ctx == 0x10040 && msg.handle == 1 && msg.sc == 0x10000);
    assert(msg.addr == 0x0100000010000000ULL && msg.size == 4096);
    assert(opd2515_rproc::rdLe32(page + 640) == 1);
    msg = pack(page, Method::Capabilities, 2);
    assert(msg.pid == 0 && msg.ctx == 0x20040 && msg.handle == 2 && msg.sc == 0x10100);
    // 2 (pv,len) pairs, 2 (num,pgidx), then two physical pages.
    const uint64_t expected[] = {
        0x0100000010000280ULL, 4, 0x0100000010000300ULL, 1020,
        1, 0x100000001ULL, 0x0100000010000000ULL, 4096, 0x0100000010000000ULL, 4096,
    };
    assert(!memcmp(page, expected, sizeof(expected)));
    assert(opd2515_rproc::rdLe32(page + 640) == 255);
    assert(!capabilities(page).valid());
    // Attributes exclude slot 0. Distinct sentinels detect off-by-one parsing.
    for (unsigned i = 1; i < 16; ++i) opd2515_rproc::wrLe32(page + 768 + 4 * (i - 1), i + 40);
    auto caps = capabilities(page);
    assert(caps.valid() && caps.hvx128 == 43 && caps.page == 44 && caps.count == 45);
    assert(caps.arch == 46 && caps.depth == 47 && caps.spatial == 48);
    assert(caps.unsignedPd == 41);
    // OPD2515_17.0.0.104 _a: both Root PD requests reported these seven
    // words. HMX zeros are a valid capability response, not execution proof.
    const uint32_t measured[] = {0, 6, 8388608, 1, 0x8381, 0, 0};
    memcpy(page + 772, measured, sizeof(measured));
    caps = capabilities(page);
    assert(caps.valid() && caps.arch == 0x8381 && caps.hvx128 == 6 && caps.depth == 0 &&
           caps.spatial == 0 && caps.page == 8388608 && caps.count == 1);
    // The first probe did not log attribute 1. Test the publication gate separately.
    caps.unsignedPd = 0;
    assert(!caps.supportsV81());
    caps.unsignedPd = 1;
    assert(caps.supportsV81());
    caps.arch = 0x8375;
    assert(!caps.supportsV81());
    caps.arch = 0x8381;
    caps.hvx128 = 0;
    assert(!caps.supportsV81());

    uint32_t response[6] = {0x20040, 0, 0xfffffffe, 0, 0, 2};
    auto *p = reinterpret_cast<uint8_t *>(response);
    int32_t ret = 0;
    assert(decode(p, 8, msg.ctx, ret) == Reply::Size);
    assert(decode(p, 12, msg.ctx + 0x10000, ret) == Reply::Context);
    assert(decode(p, 12, msg.ctx, ret) == Reply::Complete && ret == -2);
    response[3] = 2;
    assert(decode(p, 24, msg.ctx, ret) == Reply::Early);
    response[3] = 3;
    response[5] = 0;
    assert(decode(p, 24, msg.ctx, ret) == Reply::Version);
    response[5] = 2;
    assert(decode(p, 24, msg.ctx, ret) == Reply::Complete);
    response[3] = 4;
    assert(decode(p, 24, msg.ctx, ret) == Reply::Flags);
    std::puts("PASS: CDSP Root PD one-page translation, FastRPC attach, capability query and response framing");
}
