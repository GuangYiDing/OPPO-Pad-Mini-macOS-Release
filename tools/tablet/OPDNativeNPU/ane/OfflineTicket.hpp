// SPDX-License-Identifier: BSD-2-Clause-Patent
// Isolated substitute for the ANE transport, not for the model, surface,
// numerical gate or reply codec. Only accept rights from the spawned test peer.
#pragma once
#if !OPD_ANE_CHECK_FRAMES
#error Only the isolated XPC test may include OfflineTicket.hpp
#endif
#include "DetectorWire.hpp"
#include <ImageIO/ImageIO.h>
#include <xpc/xpc.h>

static bool readDetectorInput(std::vector<uint8_t> &input) {
    auto path = getenv("OPD_ANE_TEST_PNG");
    if (!path) return draw(input);
    auto url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
    auto src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
    if (!src) return false;
    auto img = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
    CFRelease(src);
    if (!img) return false;
    input.resize(480 * 480 * 4);
    auto rgb = CGColorSpaceCreateDeviceRGB();
    auto ctx = CGBitmapContextCreate(input.data(), 480, 480, 8, 480 * 4, rgb,
        uint32_t(kCGBitmapByteOrder32Little) | uint32_t(kCGImageAlphaPremultipliedFirst));
    CGColorSpaceRelease(rgb);
    if (ctx) {
        CGContextDrawImage(ctx, CGRectMake(0, 0, 480, 480), img);
        CGContextRelease(ctx);
    }
    CGImageRelease(img);
    return ctx && opd_card::match(input.data(), opd_card::testBase()) == opd_card::testBase() + 4;
}

template <class Send>
static bool checkClientFrames(uint64_t handle, Send send) {
    // Independent of the compiler: cr_td_model_v3_e5/model.mil's seven
    // declared returns on 26C5035r, in model order, with 64-byte row pitch.
    DetectorFrame frame;
    auto &r = frame.r;
    r.program = handle;
    std::vector<uint8_t> input;
    if (!readDetectorInput(input)) return false;
    r.inputs[r.nin++] = frame.buffers.make(input.size());
    if (!r.inputs[0]) return false;
    struct Plane { unsigned channels, side; };
    for (auto [channels, w] : std::array<Plane, 7>{{
         {1,240}, {1,240}, {9,120}, {1,240}, {9,120}, {1,240}, {3,120}}}) {
        unsigned rows = channels * w, pitch = (w * 2 + 63) & ~63u;
        auto sid = frame.buffers.make(size_t(rows) * pitch);
        if (!sid) return false;
        r.outputs[r.nout++] = sid;
        frame.specs.push_back({rows * w, w, rows, false, pitch});
    }
    ane::AneSurfaceScope local(frame.buffers.all);
    if (!ane::dsp_write_iosurface_bytes(r.inputs[0], input.data(), input.size())) return false;
    // 26C5035r: a 240x240 half tensor at offset 491520 has 688128
    // descriptor bytes remaining, including several unrelated outputs.
    {
        Buffers shared;
        Request view{};
        view.outputs[0] = shared.make(688128);
        view.nout = 1;
        ane::AneSurfaceScope scoped(shared.all);
        Snapshot limited;
        std::vector<ane::RawOutputLayout> layout{{240, 240, 122880}};
        if (!snapshot(view, limited, layout) || limited.at(0).size() != 122880) return false;
        layout[0].bytes = 688129;
        if (snapshot(view, limited, layout)) return false;
        layout[0].bytes = 0;
        if (snapshot(view, limited, layout)) return false;
    }
    Snapshot reference;
    for (unsigned i = 1; i <= 4; ++i) {
        if (!frame.poison()) return false;
        const uint64_t tx = 0x414e450000000000ULL | i;
        auto data = detectorPacket(r, tx);
        auto body = xpc_dictionary_create_empty();
        xpc_dictionary_set_data(body, "packet", data.data(), data.size());
        auto rights = xpc_array_create_empty();
        for (auto s : frame.buffers.all) xpc_array_append_value(rights, IOSurfaceCreateXPCObject(s));
        xpc_dictionary_set_value(body, "surfaces", rights);
        auto result = send(body);
        size_t bytes = 0;
        auto raw = xpc_dictionary_get_data(result, "response", &bytes);
        X1ECdspAneResp reply{};
        if (!raw || bytes != sizeof(reply)) return false;
        memcpy(&reply, raw, sizeof(reply));
        if (reply.reqId != i || reply.kr || !reply.sendAsync || reply.asyncRefCnt != 13 ||
            reply.asyncStatus || reply.asyncRefs[0] || reply.asyncRefs[1] != i ||
            reply.asyncRefs[2] != (tx >> 32) || reply.asyncRefs[3] != (handle >> 32) ||
            reply.asyncRefs[4] != uint32_t(handle) || reply.asyncRefs[7] != 4 ||
            reply.structOutSz != 64) return false;
        uint64_t words[8];
        memcpy(words, reply.structOut, sizeof(words));
        if (words[0] != handle || words[1] != tx || words[4] || words[5] != 4) return false;
        if (i == 1 && !snapshot(r, reference)) return false;
    }
    Snapshot actual;
    if (!snapshot(r, actual)) return false;
    auto cmp = ane::compare_surface_bytes_strict(actual, reference, frame.specs, true);
    fprintf(stderr, "isolated ticket: client=%d frames=4 outputs=%zu cos=%.7f l2=%.7f check=%s\n",
            getpid(), actual.size(), cmp.min_cos, cmp.worst_rel_l2, cmp.note.c_str());
    return cmp.ok && actual.size() == 7;
}

static bool serveDetectorFrame(xpc_object_t body, xpc_object_t result, uint64_t handle,
                               uint32_t pid, unsigned frame, uint32_t version = 0) {
    auto program = findProgram(handle, pid, version, opd_ane::NativeDirect);
    if (!body || !program || program->name != "cr_td" || pid == uint32_t(getpid())) return false;
    size_t bytes = 0;
    auto packet = xpc_dictionary_get_data(body, "packet", &bytes);
    auto rights = xpc_dictionary_get_value(body, "surfaces");
    if (!packet || bytes != sizeof(DetectorPacket) || !rights || xpc_array_get_count(rights) != 8) return false;
    Buffers shared;
    for (unsigned i = 0; i < 8; ++i) {
        auto surface = IOSurfaceLookupFromXPCObject(xpc_array_get_value(rights, i));
        if (!surface) return false;
        shared.all.push_back(surface);
    }
    X1ECdspAneReq request{};
    request.ucType = opd_ane::NativeDirect;
    request.reserved = version;
    request.selector = 2;
    request.isAsync = 1;
    request.structInSz = sizeof(DetectorPacket);
    request.structOutCap = 64;
    memcpy(request.structIn, packet, bytes);
    request.reqId = frame;
    ane::AneSurfaceScope own(shared.all, frame);
    if (frame == 1) {
        request.pid = uint32_t(getpid());
        X1ECdspAneResp denied{};
        if (submit(request, denied).ok || denied.kr != kIOReturnNotPermitted) return false;
        auto &st = ane::g_state();
        std::lock_guard<std::mutex> lock(st.mu);
        if (!st.ensure_dsp(ane::BridgeState::Clock::now() + std::chrono::seconds(5)) ||
            bool(st.info.simulated) != bool(OPD_NPU_SIMULATOR)) return false;
    }
    request.pid = pid;
    X1ECdspAneResp reply{};
    auto answer = submit(request, reply);
    if (!answer.ok || answer.program != program || answer.native != (version != 0) ||
        answer.usedNpu != (frame == 4)) return false;
    if (frame == 4) fprintf(stderr, "isolated route: binding=%s frame=4 sim=%u\n",
                            answer.native ? "hwx" : "xpc", ane::g_state().info.simulated);
    xpc_dictionary_set_data(result, "response", &reply, sizeof(reply));
    return true;
}
