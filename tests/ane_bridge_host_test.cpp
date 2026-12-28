// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wire fixtures: sqlsec/Snapdragon-Hackintosh eaa3489, X1ECdspAbi.h
// and ANEProgramRequestArgs in tools/cdsp-npu/ane_system/x1e_aned.mm.
#include "Opd2515AneEnvelope.h"
#include "../tools/tablet/OPDNativeNPU/ane/OpdAneMetadata.hpp"
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace opd_ane;

static void fifoAndLateCompletion() {
    Queue q{};
    const unsigned a = q.reserve(), b = q.reserve(), c = q.reserve();
    assert(a != b && b != c && a != c);
    assert(q.take() == NoSlot);
    // The order is publication, not which client started waiting for an event first.
    const auto idB = q.submit(b), idA = q.submit(a);
    assert(idA && idB && !q.submit(a) && q.find(idB) == NoSlot);
    assert(q.take() == b && q.find(idB) == b);
    assert(q.live(b, idB, 99, 100) && !q.live(b, idB, 100, 100));
    assert(!q.live(b, idA, 90, 100));
    Queue::Delivery ack{};
    q.entries[b].delivery = &ack;
    assert(q.acknowledge(b, false) == &ack && ack.done && !ack.ok);
    assert(!q.acknowledge(b, true));
    q.finish(b);
    assert(q.find(idB) == NoSlot && !q.abort(b));
    q.release(b);
    const auto idC = q.submit(c);
    const auto reuse = q.reserve();
    assert(reuse == b);
    const auto idD = q.submit(reuse);
    assert(idC && idD && idD != idB);
    assert(q.take() == a && q.take() == c && q.take() == reuse);
    assert(q.abort(a) && !q.abort(a) && !q.active(a));
    q.release(a);
    assert(q.reserve() == a && q.submit(a) != idA && q.take() == a);
    assert(q.find(idA) == NoSlot && q.find(idB) == NoSlot && q.find(idD) == b);
    for (unsigned i = 3; i < Slots; ++i) assert(q.reserve() != NoSlot);
    assert(q.reserve() == NoSlot);
    for (unsigned i = 0; i < Slots; ++i) {
        assert(q.abort(i) && !q.submit(i));
        q.release(i);
    }
    assert(q.take() == NoSlot && q.find(idD) == NoSlot);
    q.sequence = UINT64_MAX;
    assert(!q.submit(q.reserve()));
}

// ANEDeviceOpen stores FrameDone and refcon at +8 and +16. sqlsec
// X1ECdspService.cpp snapshots both before releasing the submission lock.
static void callbacksAndEvents() {
    Queue q{};
    X1ECdspAneReq open{};
    open.selector = 0;
    open.structInSz = 24;
    const uint64_t oldTarget[] = {0, 0xaaff001122334455ULL, 0x10001};
    const uint64_t newTarget[] = {0, 0x7788990011223344ULL, 0x20002};
    FrameTarget registered{};
    std::memcpy(open.structIn, oldTarget, sizeof(oldTarget));
    registered.update(open, 0);
    const unsigned submitted = q.reserve(registered);
    assert(q.submit(submitted) && q.take() == submitted);
    std::memcpy(open.structIn, newTarget, sizeof(newTarget));
    registered.update(open, -1);
    assert(registered.function == oldTarget[1]);
    registered.update(open, 0);
    unsigned waiting = q.reserve(registered);
    assert(q.entries[waiting].target.context == newTarget[2]);
    q.finish(submitted);
    assert(q.entries[submitted].target.function == oldTarget[1]);
    assert(q.entries[submitted].target.context == oldTarget[2]);
    assert(q.eventStep(waiting, 20, 100, 9, 10) == Queue::Poll);
    assert(q.eventStep(waiting, 20, 100, 10, 10) == Queue::Signalled);
    assert(q.eventStep(waiting, 100, 100, 9, 10) == Queue::Expired);
    // Disconnecting the worker, client close or sleep wakes the waiting
    // submitter before its event fires, even without another ANE request.
    assert(q.abort(waiting));
    assert(q.eventStep(waiting, 21, 100, 9, 10) == Queue::Interrupted);
    assert(q.eventStep(waiting, 21, 100, 10, 10) == Queue::Interrupted);
    assert(!q.submit(waiting));
    q.release(submitted);
    open.selector = 1; // DeviceClose must clear any saved callback.
    registered.update(open, 0);
    const auto next = q.reserve(registered);
    assert(next == submitted && !q.entries[next].target.function && !q.entries[next].target.context);
}

// 26C5035r: both /System/Library/LaunchDaemons/com.apple.ane*.plist
// launch events match IOResources boolean true. An existing owner is not ours.
static void providerSignals() {
    using State = ProviderSignals::State;
    struct Resources {
        State values[2];
        int refuse = -1;
        unsigned writes = 0;
        State read(unsigned i) const { return values[i]; }
        void write(unsigned i, State value) {
            ++writes;
            if (int(i) != refuse) values[i] = value;
        }
    };
    ProviderSignals pair{};
    Resources io{{State::Absent, State::Off}};
    assert(!strcmp(pair.key(0), "aned") && !strcmp(pair.key(1), "aneuserd"));
    assert(pair.publish(io) && io.values[0] == State::On && io.values[1] == State::On);
    assert(!pair.publish(io) && io.writes == 2);
    assert(pair.restore(io) && io.values[0] == State::Absent && io.values[1] == State::Off);
    assert(pair.restore(io) && io.writes == 4);
    io.values[1] = State::On;
    assert(!pair.publish(io) && io.writes == 4);
    io.values[1] = State::Other;
    assert(!pair.publish(io) && io.writes == 4);
    io.values[1] = State::Off;
    io.refuse = 1;
    assert(!pair.publish(io) && pair.owned == 1);
    assert(pair.restore(io) && io.values[0] == State::Absent && io.values[1] == State::Off);
    io.refuse = -1;
    assert(pair.publish(io));
    io.values[1] = State::Other;
    assert(!pair.restore(io) && io.values[1] == State::Other && io.values[0] == State::Absent);
}

// 26C5035r ANEServices 10.203 (arm64e): ANE_ProgramCreate at
// 0x1b257fbd8 (2 -> 3) and ANEProgramCreateArgsOutput_SetupPointers
// at 0x1b257ff10. /usr/libexec/aned passes the owning PID through
// ProgramDefinition+0x168; ANEServices copies that field to +0x180.
// Fixed, distinct addresses below are wire values, never local pointers.
static void nativeProgram() {
    using Error = NativeEnvelope::Error;
    static_assert(NativeOutputBytes == 232 && NativeExtraBytes == 8160);
    Queue q{};
    assert(q.controller(45) == 1 && q.controller(45) == 2);
    X1ECdspAneReq close{};
    assert(!q.takeClose(close));
    q.closeController(1);
    q.closeController(1);
    assert(q.takeClose(close) && close.pid == 45 && close.reserved == 1 &&
           close.ucType == NativeControl && close.selector == 1 && !close.reqId);
    assert(!q.takeClose(close));
    for (int j = 0; j < 100; ++j) {
        auto token = q.controller(46);
        assert(token && token > 2);
        q.closeController(token);
        assert(q.takeClose(close) && close.reserved == token && close.pid == 46);
    }
    q.controllers = UINT32_MAX - 1;
    assert(q.controller(45) == UINT32_MAX && !q.controller(45) && !q.controller(45));
    for (unsigned s = 0; s <= 6; ++s) assert(permittedCall(false, 2, false, s, false));
    assert(!permittedCall(false, 2, true, 7, false));
    for (unsigned s : {2u, 3u, 7u}) {
        assert(permittedCall(true, 2, true, s, false));
        assert(!permittedCall(true, 2, false, s, false));
        assert(!permittedCall(true, 2, true, s, true));
        assert(!permittedCall(true, 1, false, s, false));
    }
    assert(permittedCall(true, 1, false, 2, true));
    constexpr uint64_t arg = 0x10000, out = 0x20000, table = 0x30000;
    constexpr uint64_t program = 0x80000, handle = 0x5312345678ULL;
    const uint64_t words[] = {arg, 3464, out, 232};
    uint64_t content[2] = {program, 70000};
    uint32_t pid = 639;
    uint8_t header[232]{};
    auto read = [&](uint64_t at, void *dst, size_t n) {
        if (at == arg && n == 16) std::memcpy(dst, content, n);
        else if (at == arg + 0x180 && n == 4) std::memcpy(dst, &pid, n);
        else if (at == out && n == 232) std::memcpy(dst, header, n);
        else return false;
        return true;
    };
    X1ECdspAneReq r{};
    r.selector = r.ucType = 2;
    r.pid = 300;
    r.reserved = 4;
    r.structInSz = 32;
    std::memcpy(r.structIn, words, sizeof(words));
    NativeSource src{};
    NativeEnvelope create{};
    assert(create.decode(r, 0, src, read) == Error::None);
    assert(src.ownerPid == 639 && src.program == program && src.bytes == 70000);
    assert(src.contains(69999, 1) && !src.contains(69999, 2) && !src.contains(UINT64_MAX, 2));
    assert(create.output == out && !create.handle && !create.wantsMetadata());

    // A 56-byte private request must never pass as a native caller envelope.
    auto denied = r;
    denied.structInSz = sizeof(NativeCreate);
    assert(create.decode(denied, 0, src, read) == Error::Shape);
    denied = r;
    denied.ucType = 1;
    assert(create.decode(denied, 0, src, read) == Error::Shape);
    denied = r;
    denied.isAsync = 1;
    assert(create.decode(denied, 0, src, read) == Error::Shape);
    assert(create.decode(r, 1, src, read) == Error::Shape);
    denied = r;
    denied.structIn[8] ^= 1;
    assert(create.decode(denied, 0, src, read) == Error::Shape);
    denied = r;
    std::memset(denied.structIn + 16, 0xff, 8);
    assert(create.decode(denied, 0, src, read) == Error::Range);
    content[1] = uint64_t(NativeMaxProgram) + 1;
    assert(create.decode(r, 0, src, read) == Error::Range);
    content[1] = 70000;
    pid = UINT32_MAX;
    assert(create.decode(r, 0, src, read) == Error::Owner);
    pid = 639;

    NativeCreate data{};
    data.ownerPid = src.ownerPid;
    data.ownerVersion = 127;
    auto packed = r;
    std::memset(packed.structIn + 32, 0xfa, sizeof(packed.structIn) - 32);
    create.pack(packed, data);
    assert(packed.structInSz == 56 && packed.structOutCap == 232 && packed.reserved == 4);
    assert(!std::memcmp(packed.structIn, &data, sizeof(data)));
    for (size_t i = sizeof(data); i < sizeof(packed.structIn); ++i) assert(!packed.structIn[i]);

    X1ECdspAneResp reply{};
    reply.structOutSz = 232;
    detectorMetadata(handle, reply.structOut, nullptr, opd_ane::DetectorLayout::Standalone);
    assert(create.accepts(reply));
    unsigned writes = 0;
    auto write = [&](uint64_t at, const void *bytes, size_t n) {
        if (at == out && n == 232) std::memcpy(header, bytes, n);
        else if (at != table || n != 8160 || writes) return false;
        ++writes;
        return true;
    };
    assert(create.store(reply, write) && writes == 1);
    assert(u64(header) == handle && u32(header + 0x48) == 1 && u32(header + 0x90) == 7);
    assert(u32(header + 0x94) == 1 && !u64(header + 0xd8) && !u64(header + 0xe0));

    r.selector = 3;
    NativeEnvelope finish{};
    auto pair = [&](uint64_t ptr, uint64_t n) {
        std::memcpy(header + 0xd8, &ptr, 8);
        std::memcpy(header + 0xe0, &n, 8);
    };
    for (const uint64_t bad : {uint64_t(0), arg, out, program, UINT64_MAX}) {
        pair(bad, 8160);
        assert(finish.decode(r, 0, src, read) == Error::Table);
    }
    pair(table, 8159);
    assert(finish.decode(r, 0, src, read) == Error::Table);
    pair(table, 8160);
    assert(finish.decode(r, 0, src, read) == Error::None);
    assert(finish.handle == handle && finish.wantsMetadata());
    writes = 0;
    assert(!finish.accepts(reply) && !finish.store(reply, write) && !writes);
    assert(nativeMetadataTransfer({300, 0, NativeInstallMetadata, 8160, 0x60000}));
    assert(!nativeMetadataTransfer({300, 1, NativeInstallMetadata, 8160, 0x60000}));
    assert(!nativeMetadataTransfer({300, 0, NativeInstallMetadata, 8159, 0x60000}));
    assert(!nativeMetadataTransfer({300, 0, NativeInstallMetadata, 8160, UINT64_MAX}));
    // 26C5035r Vision: main_ane_128 uses global input indices 2,3
    // and output 1. Each of the 22 widths has its own symbol slots.
    uint8_t sequence[232]{};
    std::memcpy(sequence, header, sizeof(sequence));
    sequence[0x48] = 44; sequence[0x90] = 22; sequence[0x94] = 22;
    // 0@default plus 60 Espresso procedures: one input/output slot each.
    assert(nativeMetadataTransfer({301, 0, NativeInstallMetadata, 256200, 0x60000}));
    assert(!nativeMetadataTransfer({301, 0, NativeInstallMetadata, 256199, 0x60000}));
    assert(nativeMetadataTransfer({301, 0, NativeInstallMetadata, 106920, 0x60000}));
    assert(!nativeMetadataTransfer({301, 0, NativeInstallMetadata, 106919, 0x60000}));
    uint8_t saved[232];
    std::memcpy(saved, header, 232);
    std::memcpy(header, sequence, 232);
    NativeEnvelope seq{};
    assert(seq.decode(r, 0, src, read) == Error::Table);
    pair(table, 106920);
    assert(seq.decode(r, 0, src, read) == Error::None);
    assert(!seq.accepts(reply)); // detector reply on a sequence ticket
    header[0x94] = 21;
    assert(seq.decode(r, 0, src, read) == Error::Table);
    std::memcpy(header, saved, 232);
    uint8_t metadata[8160];
    detectorMetadata(handle, reply.structOut, metadata, opd_ane::DetectorLayout::Standalone);
    assert(validNativeMetadata(metadata));
    constexpr auto proc = 660 * 8;
    metadata[proc + 0x600] = 2;
    assert(!validNativeMetadata(metadata));
    metadata[proc + 0x600] = 1;
    metadata[proc + 0x604] = 1;
    assert(!validNativeMetadata(metadata));
    metadata[proc + 0x604] = 0;
    assert(validNativeMetadata(metadata));
    finish.metadata = metadata;
    assert(!finish.wantsMetadata() && finish.accepts(reply));
    reply.structOut[0] ^= 1;
    assert(!finish.accepts(reply));
    reply.structOut[0] ^= 1;
    reply.structOutSz = 231;
    assert(!finish.accepts(reply));
    reply.structOutSz = 232;
    // The provider cannot choose the copyout destination or replace it
    // with another pointer in the 232-byte header.
    std::memset(reply.structOut + 0xd8, 0xff, 16);
    assert(finish.store(reply, write) && writes == 2);
    assert(u64(header + 0xd8) == table && u64(header + 0xe0) == 8160);
    std::memset(metadata + 44, 'x', 512);
    assert(!validNativeMetadata(metadata));
}

// aned opens its controller at startup, before there is a userspace
// provider. This must never admit a model, an async request or a direct client.
static void earlyController() {
    uint8_t input[136]{}, output[136]{};
    input[8] = 42;
    assert(earlyControl(true, 0, input, sizeof(input), output, sizeof(output)));
    assert(output[8] == 42 && output[0x1c] == 1);
    assert(!earlyControl(false, 0, input, 136, output, 136));
    assert(!earlyControl(true, 0, input, 135, output, 136));
    assert(!earlyControl(true, 0, input, 136, output, 135));
    input[0] = 1;
    assert(!earlyControl(true, 0, input, 136, output, 136));
    for (unsigned s = 2; s <= 6; ++s)
        assert(!earlyControl(true, s, input, 136, output, 136));
    assert(earlyControl(true, 7, nullptr, 0, output, 128));
    for (unsigned i = 0; i < 128; ++i) assert(!output[i]);
    assert(!earlyControl(true, 7, nullptr, 0, output, 127));
    assert(earlyControl(true, 1, nullptr, 0, nullptr, 0));
}

// 26C5035r: actual _ANEModel attributes after loading TextRecognition's
// detector through Core ML, not the in-process compiler's stand-alone report.
static void coreMLSymbols() {
    uint8_t header[232], table[8160];
    constexpr const char *expected[] = {
        "link_score_horizontal_ane@output", "link_score_vertical_ane@output",
        "orientation_score_ane@output", "region_score_ane@output",
        "script_feature_ane@output", "table_score_ane@output", "text_type_score_ane@output"
    };
    detectorMetadata(42, header, table, opd_ane::DetectorLayout::CoreML);
    assert(validNativeMetadata(table));
    assert(!std::strcmp(reinterpret_cast<char *>(table + 44), "img_input"));
    assert(!std::strcmp(reinterpret_cast<char *>(table + 5280), "main_ane"));
    for (unsigned i = 0; i < 7; ++i) {
        assert(!std::strcmp(reinterpret_cast<char *>(table + 968 + 512 * i), expected[i]));
        assert(u32(table + 5280 + 0x604 + 4 * i) == i);
    }
}

// Real 26C5035r ANEFModelDescription and h13 NetworkStatusList, W384.
// The symbol groups contain 44 inputs and 22 outputs, not three slots.
static void sequenceSymbols() {
    uint8_t header[232], table[106920];
    sequenceMetadata(93, header, table, TextProgram::Orientation);
    assert(u64(header) == 93 && nativeTableBytes(header) == sizeof(table));
    assert(validNativeMetadata(table, sizeof(table)));
    const auto *out = table + 44 * 660;
    auto *w384 = table + 66 * 660 + 12 * 2880;
    assert(!std::strcmp(reinterpret_cast<char *>(w384), "main_ane_384"));
    assert(u32(w384 + 0x200) == 12 && u32(w384 + 0x204) == 24 && u32(w384 + 0x208) == 25);
    assert(u32(w384 + 0x604) == 12 && u32(table + 24 * 4) == 98304 && u32(table + 25 * 4) == 1280000);
    assert(u32(out + 12 * 4) == 49152);
    assert(!std::strcmp(reinterpret_cast<char *>(table + 44 * 44 + 25 * 512), "pe_pe_to_fp16"));
    assert(!std::strcmp(reinterpret_cast<const char *>(out + 44 * 22 + 12 * 512), "output_label_prob_map_ane@output"));
    w384[0x208] = 24;
    assert(!validNativeMetadata(table, sizeof(table)));
    sequenceMetadata(94, header, table, TextProgram::Latin);
    assert(u32(out + 12 * 4) == 344064 && validNativeMetadata(table, sizeof(table)));
    w384[0x604] = 13;
    assert(!validNativeMetadata(table, sizeof(table)));
}

static void cjSymbols() {
    uint8_t header[232];
    static uint8_t table[256200];
    cjMetadata(95, header, table);
    assert(nativeTableBytes(header) == sizeof(table) && validNativeMetadata(table, sizeof(table)));
    auto *proc = table + 122 * 660;
    auto *out = table + 61 * 660;
    assert(!std::strcmp(reinterpret_cast<char *>(proc), "0@default"));
    assert(u32(table) == 32768 && u32(out) == 38400);
    auto *w350 = proc + 47 * 2880;
    assert(!std::strcmp(reinterpret_cast<char *>(w350), "0@img_input_1_4_1_32_350_"));
    assert(!std::strcmp(reinterpret_cast<char *>(out + 44 * 61 + 47 * 512), "output.3@output"));
    assert(u32(w350 + 0x204) == 47 && u32(w350 + 0x604) == 47);
    assert(u32(table + 4 * 47) == 90112 && u32(out + 4 * 47) == 135168);
    assert(u32(out + 4 * 60) == 4608);
    w350[0x604] = 46;
    assert(!validNativeMetadata(table, sizeof(table)));
}

int main() {
    cjSymbols();
    sequenceSymbols();
    coreMLSymbols();
    earlyController();
    nativeProgram();
    providerSignals();
    static_assert(sizeof(X1ECdspAneReq) == 3752 && sizeof(X1ECdspAneResp) == 3872);
    static_assert(offsetof(X1ECdspAneReq, structIn) == 168);
    static_assert(offsetof(X1ECdspAneResp, structOut) == 288);
    static_assert(sizeof(OpdAneTransferIn) == 32 && sizeof(OpdAneTransferOut) == 16);
    fifoAndLateCompletion();
    callbacksAndEvents();
    X1ECdspAneReq req{};
    req.selector = 2;
    req.structInSz = 3152;
    Surfaces s{};
    assert(s.parse(req) && !s.count); // synchronous create, no surfaces
    req.isAsync = 1;
    auto put = [&](unsigned off, uint32_t n) { std::memcpy(req.structIn + off, &n, 4); };
    put(0x20, 1);
    put(0x81c, 2);
    put(0x24, 777);
    put(0x28, 9);
    put(0x2c, 3);
    assert(s.parse(req) && s.count == 3);
    assert(s.index(777, OpdAneRead) == 0 && s.index(777, OpdAneWrite) == MaxSurfaces);
    assert(s.index(9, OpdAneRead) == 1 && s.index(3, OpdAneWrite) == 2);
    assert(s.index(1, OpdAneRead) == MaxSurfaces && s.index(3, 2) == MaxSurfaces);
    req.structInSz = 0x81f;
    assert(!s.parse(req) && !s.count);
    req.structInSz = 3152;
    put(0x20, UINT32_MAX);
    assert(!s.parse(req));
    put(0x20, 1);
    put(0x81c, 255);
    assert(!s.parse(req));
    put(0x81c, 254);
    assert(!s.parse(req)); // remaining IDs are zero
    for (unsigned i = 0; i < 255; ++i) put(0x24 + 4 * i, i + 1);
    assert(s.parse(req) && s.index(255, OpdAneWrite) == 254);
    assert(validTransfer({1, 2, OpdAneRead, 0, 0}));
    assert(!validTransfer({1, 2, OpdAneWrite, 0, 0}));
    assert(!validTransfer({1, 2, OpdAneRead, 2, UINT64_MAX}));
    assert(!validTransfer({1, 2, OpdAneRead, OPD_ANE_MAX_BYTES + 1, 4096}));
    assert(capacity(100, 500, 600) == 500 && !capacity(UINT64_MAX, 3, 100));
    // IOSurface allocation and backing descriptor are separate bounds.
    assert(capacity(101, 500, 600) == 499);
    assert(capacity(16384, 131072, 139264) == 122880);
    assert(!capacity(600, 1, 600) && !capacity(601, 1, 600));
    assert(!capacity(0, 0, 4096));
    assert(!capacity(0, OPD_ANE_MAX_BYTES + 1, UINT64_MAX));
    assert(capacity(UINT64_MAX - 8, 16, UINT64_MAX) == 8);
    assert(eventsFit(4096, 64, 64) && !eventsFit(UINT64_MAX, 1, 1) && !eventsFit(1, 65, 0));
    X1ECdspAneResp r{};
    req.structOutCap = 64;
    r.structOutSz = 64;
    r.sendAsync = 1;
    r.asyncRefCnt = 13;
    assert(validResponse(r, req, 0));
    assert(needsDelivery(r, false));
    r.sendAsync = 0;
    assert(!needsDelivery(r, false) && needsDelivery(r, true));
    r.sendAsync = 1;
    r.kr = -1;
    assert(!needsDelivery(r, false));
    r.kr = 0;
    r.asyncRefCnt = 17;
    assert(!validResponse(r, req, 0));
    r.asyncRefCnt = 13;
    r.scalarOutCnt = 1;
    assert(!validResponse(r, req, 0));
    r.structOutSz = 65;
    assert(!validResponse(r, req, 1));
    std::puts("ANE: compiled program envelope and metadata, IOResources pair/rollback, FIFO, timeout/reconnect, wire bounds, per-request surface rights passed");
}
