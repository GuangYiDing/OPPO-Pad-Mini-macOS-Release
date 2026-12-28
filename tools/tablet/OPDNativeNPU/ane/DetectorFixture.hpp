// SPDX-License-Identifier: BSD-2-Clause-Patent
// Own all fixture surfaces until the last asynchronous completion.
#pragma once
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <vector>

namespace {
struct Buffers {
    std::vector<IOSurfaceRef> all;
    ~Buffers() { for (auto s : all) CFRelease(s); }

    uint32_t make(size_t bytes) {
        NSDictionary *props = @{(id)kIOSurfaceAllocSize: @(bytes)};
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!s) return 0;
        all.push_back(s);
        return IOSurfaceGetID(s);
    }
};

static bool draw(std::vector<uint8_t> &pixels) {
    constexpr int side = 480;
    pixels.assign(side * side * 4, 255);
    auto rgb = CGColorSpaceCreateDeviceRGB();
    auto ctx = CGBitmapContextCreate(pixels.data(), side, side, 8, side * 4, rgb,
        uint32_t(kCGBitmapByteOrder32Little) | uint32_t(kCGImageAlphaPremultipliedFirst));
    CGColorSpaceRelease(rgb);
    if (!ctx) return false;
    CTFontRef font = CTFontCreateWithName(CFSTR("PingFangSC-Regular"), 34, nullptr);
    NSDictionary *attr = @{(__bridge id)kCTFontAttributeName: (__bridge id)font};
    CGFloat y = 385;
    for (NSString *text in @[@"OPPO Pad Mini", @"实况文本  中文识别", @"Room A 103", @"会议时间 10:30"]) {
        NSAttributedString *line = [[NSAttributedString alloc] initWithString:text attributes:attr];
        auto ct = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)line);
        CGContextSetTextPosition(ctx, 24, y);
        CTLineDraw(ct, ctx);
        CFRelease(ct);
        y -= 92;
    }
    CFRelease(font);
    CGContextRelease(ctx);
    return true;
}

} // namespace
