// SPDX-License-Identifier: BSD-2-Clause-Patent
// The parent owns the loader's input and output buffers, and the child
// independently owns the images. No Apple job or kernel registration.
#pragma once
#include "Opd2515AneEnvelope.h"
#include "Opd2515AneIdentity.h"

namespace {
using namespace opd_ane;
static constexpr uint32_t TestVersion = 37; // stand-in for kernel pidversion, never used in the daemon
static NativePrograms controls;
static X1ECdspAneReq controlRequest(unsigned selector, unsigned bytes, unsigned cap) {
    static uint64_t serial = 100;
    X1ECdspAneReq q{};
    q.reqId = ++serial;
    q.ucType = NativeControl;
    q.pid = getpid();
    q.reserved = 73;
    q.selector = selector;
    q.structInSz = bytes;
    q.structOutCap = cap;
    return q;
}
static X1ECdspAneResp invoke(const X1ECdspAneReq &q, bool expected = true) {
    X1ECdspAneResp out{};
    auto noTable = [](uint8_t *, size_t) { return false; };
    auto done = [&](const X1ECdspAneResp &r) { out = r; return true; };
    CHECK(controls.handle(q, noTable, done) == expected);
    CHECK(out.reqId == q.reqId && bool(out.kr) != expected);
    return out;
}

struct LoaderCall {
    uint8_t args[0xd88]{};
    uint8_t header[0xe8]{};
    uint8_t table[8160]{};
    NSData *hwx;

    LoaderCall(NSData *image, uint32_t owner) : hwx(image) {
        const uint64_t source[] = {uintptr_t(image.bytes), image.length};
        memcpy(args, source, sizeof(source));
        memcpy(args + 0x180, &owner, 4);
    }
    X1ECdspAneReq snapshot(unsigned selector, NativeEnvelope &envelope) {
        auto q = controlRequest(selector, 32, 0);
        const uint64_t layout[] = {uintptr_t(args), 0xd88, uintptr_t(header), 0xe8};
        memcpy(q.structIn, layout, sizeof(layout));
        NativeSource src{};
        auto read = [](uint64_t va, void *p, size_t n) { memcpy(p, (const void *)va, n); return true; };
        CHECK(envelope.decode(q, 0, src, read) == NativeEnvelope::Error::None);
        CHECK(src.program == uintptr_t(hwx.bytes) && src.bytes == hwx.length);
        NativeCreate c{};
        CHECK(nativeIdentity(src.bytes, c.identity, [&](uint64_t off, void *dst, size_t n) {
            return src.contains(off, n) && read(src.program + off, dst, n);
        }));
        c.ownerPid = src.ownerPid;
        c.ownerVersion = TestVersion;
        c.handle = envelope.handle;
        envelope.pack(q, c);
        return q;
    }
    uint64_t load() {
        NativeEnvelope first{};
        auto begin = snapshot(2, first);
        auto result = invoke(begin);
        invoke(begin, false); // live creation cannot be replaced by a duplicate
        auto write = [&](uint64_t va, const void *p, size_t n) {
            CHECK((va == uintptr_t(header) && n == sizeof(header)) || (va == uintptr_t(table) && n == sizeof(table)));
            memcpy((void *)va, p, n);
            return true;
        };
        CHECK(first.store(result, write));
        const auto h = u64(header);
        CHECK(h && u32(header + 0x48) == 1 && u32(header + 0x90) == 7 && u32(header + 0x94) == 1);
        const uint64_t extra[] = {uintptr_t(table), 660 * (1 + 7) + 2880};
        memcpy(header + 0xd8, extra, sizeof(extra));
        NativeEnvelope second{};
        auto bind = snapshot(3, second);
        auto wrong = bind;
        ++wrong.reserved; // not the same control connection
        invoke(wrong, false);
        wrong = bind;
        wrong.structIn[offsetof(NativeCreate, ownerVersion)] ^= 1;
        invoke(wrong, false);
        CHECK(!findProgram(h, u32(args + 0x180), TestVersion, NativeDirect));
        CHECK(controls.handle(bind, [&](uint8_t *p, size_t n) {
            CHECK(second.wantsMetadata() && n == sizeof(table) && validNativeMetadata(p));
            // The kernel retains a private table until delivery.
            memcpy(tableCopy, p, n);
            second.metadata = tableCopy;
            return true;
        }, [&](const X1ECdspAneResp &r) { return second.store(r, write); }));
        CHECK(u64(header) == h && u64(header + 0xd8) == uintptr_t(table) && u64(header + 0xe0) == sizeof(table));
        CHECK(!strcmp((char *)table + 44, "img_input"));
        CHECK(!strcmp((char *)table + 660 + 44 * 7 + 3 * 512, "region_score@output"));
        CHECK(!strcmp((char *)table + 8 * 660, "main"));
        invoke(bind, false);
        return h;
    }
    uint8_t tableCopy[8160]{};
};

static uint64_t startCompiled(uint32_t owner) {
    auto open = invoke(controlRequest(0, 136, 136));
    CHECK(open.structOutSz == 136 && open.structOut[0x1c] == 1);
    CHECK(invoke(controlRequest(7, 0, 128)).structOutSz == 128);
    const char *path = getenv("OPD_ANE_TEST_HWX");
    CHECK(path);
    NSData *image = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path]];
    CHECK(image.length > 16384);
    // Keep the original symbols and model token; one changed constant
    // must still make this a different program.
    NSMutableData *other = [image mutableCopy];
    auto *bytes = static_cast<uint8_t *>(other.mutableBytes);
    bytes[image.length - 16384] ^= 1;
    NativeEnvelope env{};
    auto bad = LoaderCall(other, owner).snapshot(2, env);
    CHECK(invoke(bad, false).kr == int32_t(kIOReturnUnsupported));
    LoaderCall call(image, owner);
    const auto h = call.load();
    CHECK(!findProgram(h, owner, TestVersion, NativeDirect));
    auto prep = controlRequest(4, 56, 56);
    memcpy(prep.structIn, &h, 8);
    invoke(prep, false);
    memcpy(prep.structIn + 0x30, &owner, 4);
    auto prepared = invoke(prep);
    CHECK(prepared.structOutSz == 56 && u64(prepared.structOut + 0x18));
    CHECK(!findProgram(h, owner, TestVersion + 1, NativeDirect));
    CHECK(!findProgram(h, getpid(), TestVersion, NativeDirect));
    CHECK(!findProgram(h, owner, TestVersion, NativeControl));
    CHECK(findProgram(h, owner, TestVersion, NativeDirect));
    auto direct = controlRequest(0, 136, 136);
    direct.pid = owner;
    direct.ucType = NativeDirect;
    direct.reserved = TestVersion;
    memcpy(direct.structIn, &h, 8);
    CHECK(!invoke(direct).structOut[0x1c]);
    auto map = controlRequest(5, 3112, 3112);
    map.ucType = NativeDirect; map.pid = owner; map.reserved = TestVersion; map.scalarInCnt = 1;
    memcpy(map.structIn + 0xc08, &h, 8);
    CHECK(invoke(map).scalarOutCnt == 1);
    map.selector = 6; map.structOutCap = 0; map.scalarInCnt = 0;
    invoke(map);
    CHECK(findProgram(h, owner, TestVersion, NativeDirect));
    fprintf(stderr, "HWX cr_td: loader=%d evaluator=%u envelope=32 header=232 table=8160 prepared=1\n",
            getpid(), owner);
    return h;
}

static void finishCompiled(uint64_t h, uint32_t owner) {
    auto close = controlRequest(5, 56, 0);
    memcpy(close.structIn, &h, 8);
    invoke(close);
    CHECK(!findProgram(h, owner, TestVersion, NativeDirect));
    auto destroy = controlRequest(6, 16, 0);
    memcpy(destroy.structIn, &h, 8);
    auto alien = destroy;
    ++alien.reserved;
    invoke(alien, false);
    invoke(destroy);
    invoke(destroy, false);
    // mediaanalysisd destroys and recreates the same detector per image.
    // A new ticket must retain numerical history, not the old capability.
    const auto fresh = startCompiled(owner);
    CHECK(fresh != h && !findProgram(h, owner, TestVersion, NativeDirect));
    auto next = findProgram(fresh, owner, TestVersion, NativeDirect);
    CHECK(next && next->gates.count(0) && next->gates.at(0).promoted());
    next.reset();
    auto disconnect = controlRequest(1, 0, 0);
    disconnect.reqId = 0;
    CHECK(controls.handle(disconnect, [](uint8_t *, size_t) { return false; },
                          [](const X1ECdspAneResp &) { CHECK(false); return false; }));
    CHECK(!findProgram(fresh, owner, TestVersion, NativeDirect));
    puts("HWX PASS: two-stage create, prepare, cross-process evaluation, unprepare and destroy");
}
} // namespace
