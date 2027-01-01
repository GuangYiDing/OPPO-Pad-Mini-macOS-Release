// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) for Opd2515GpuCutOff.h: a stuck GPU is switched off in the stock driver's order, and has nothing under
// way when its power goes.
//
// The order, the registers and the waiting times are written down here once more from OPPO's published driver (adreno_gen8_gmu.c and
// gen8_reg.h). The model of the way to the memory is a simple one: a shader that never ends asks again and again; a reinit throws away what
// is inside; a halt lets what is under way end and keeps new requests back, as long as it is set; while the controller's fence is up, a
// write to the GPU's side is dropped. What the real bus does when power goes with a request under way, this test cannot say.

#include "Opd2515GpuCutOff.h"

#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

namespace {

int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// The numbers, written down once more from gen8_reg.h of the stock driver
constexpr uint32_t kHalt = 0x3c45, kHaltAck = 0x3c46, kReinit = 0x3c49, kReinitDone = 0x3c4a, kFenceCtrl = 0x23b10, kFenceClr = 0x23b14, kFalNext = 0x1f7ed,
                   kCm3Reset = 0x1f800, kHostMask = 0x23b06, kHostClr = 0x23b04, kG2hMask = 0x1f993, kG2hClr = 0x1f991;
const uint32_t kTcs[10] = { 0x34a, 0x3f2, 0x49a, 0x542, 0x5ea, 0x692, 0x73a, 0x7e2, 0x88a, 0x932 };

struct Gpu {
    bool shaderRuns = true, fenceUp = true, controllerRuns = true, inReset = false, halted = false, deaf = false;   // deaf: the reinit never answers
    uint32_t underWay = 40, done = 0, enable = 0, lostWithPower = 0;
    std::vector<uint32_t> written, asked;
    std::string order;

    void time() {                                   // a little of it goes by
        if (shaderRuns && !halted && !inReset) underWay += 3;
        if (halted || (inReset && !deaf)) underWay = 0;
        if (inReset && !deaf) done = 1;
    }
    void write(uint32_t reg, uint32_t v) {
        time();
        written.push_back(reg);
        if (reg == kFenceCtrl) fenceUp = v != 0;
        if (reg == kCm3Reset && v == 1) { controllerRuns = false; order += 'C'; }
        if (fenceUp) return;
        if (reg == kReinit) enable = v;
        if (reg == kReinitDone && enable == 1) { inReset = true; done = 0; order += 'R'; }
        if (reg == kHalt) { halted = (v & 2u) != 0; order += halted ? 'H' : 'h'; }
    }
    void flush() { time(); }
    bool wait(uint32_t reg, uint32_t mask, uint32_t want, uint32_t us) {
        time();
        CHECK(us == 100000);
        const uint32_t v = reg == kReinitDone ? done : reg == kHaltAck ? (halted ? 2u : 0u) : 0u;
        return (v & mask) == want;
    }
    bool waitRscc(uint32_t reg, uint32_t mask, uint32_t want, uint32_t us) {
        CHECK(mask == 1 && want == 1 && us == 1000);
        asked.push_back(reg);
        return true;
    }
    void say(const opd2515_gpu_cut_off::Seen &) { order += '.'; }
    void gpuOff() { time(); lostWithPower = underWay; shaderRuns = false; order += 'G'; }
    void controllerOff() { order += 'S'; }
};

void testStuck() {
    Gpu g;
    const opd2515_gpu_cut_off::Seen s = opd2515_gpu_cut_off::run(g);
    CHECK(s.votesDone && s.emptied && s.halted);
    CHECK(g.lostWithPower == 0 && g.halted);        // and the way is still shut when the power goes
    CHECK(g.order == "CRH.GS");                      // the controller first, its own part last
    CHECK(!g.controllerRuns && g.asked == std::vector<uint32_t>(kTcs, kTcs + 10));
    CHECK(g.written == (std::vector<uint32_t>{ kG2hMask, kHostMask, kG2hClr, kHostClr, kFalNext, kFenceClr, kFenceCtrl, kCm3Reset, kReinit, kReinitDone, kHalt }));
}

// The halts of an ordinary power-down, which a stuck GPU got as well. Even where both are answered and everything under way ends, a shader
// that still runs goes on as soon as they are taken back.
void testHaltsTakenBack() {
    Gpu g;
    g.fenceUp = false;
    g.write(kHalt, 1);
    g.write(kHalt, 2);
    g.flush();
    CHECK(g.underWay == 0);
    g.write(kHalt, 0);
    g.gpuOff();
    CHECK(g.lostWithPower != 0);
}

void testNoAnswer() {                               // it is said, and the rest is done all the same
    Gpu g;
    g.deaf = true;
    const opd2515_gpu_cut_off::Seen s = opd2515_gpu_cut_off::run(g);
    CHECK(!s.emptied && s.halted && g.halted && g.order == "CRH.GS");
}

}  // namespace

int main() {
    testStuck();
    testHaltsTakenBack();
    testNoAnswer();
    if (failures) return std::printf("gpu_cut_off_host_test: %d failure(s)\n", failures), 1;
    std::puts("gpu_cut_off_host_test: all passed (a stuck GPU goes off in the stock order, with the way to the memory shut)");
}
