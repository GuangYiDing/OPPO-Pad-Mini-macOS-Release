// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only generates test inputs and checks a user-initiated native Copy.
// No Vision, OCR, NPU client, library access or UI automation.
#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <ImageIO/ImageIO.h>
#include "CardMarker.h"

static NSString *phrase(bool photos, unsigned code) {
    return [NSString stringWithFormat:@"%@ %u", photos ? @"Forest" : @"River", code];
}

static bool card(NSString *path, unsigned base, unsigned n) {
    const unsigned code = base + n;
    const bool photos = n > 4;
    auto rgb = CGColorSpaceCreateDeviceRGB();
    const auto flags = uint32_t(kCGBitmapByteOrder32Little) | uint32_t(kCGImageAlphaPremultipliedFirst);
    auto ctx = CGBitmapContextCreate(nullptr, 960, 960, 8, 960 * 4, rgb, flags);
    CGColorSpaceRelease(rgb);
    if (!ctx) return false;
    CGContextScaleCTM(ctx, 2, 2);
    CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
    CGContextFillRect(ctx, CGRectMake(0, 0, 480, 480));
    CGContextSetRGBFillColor(ctx, 0, 0, 0, 1);
    for (unsigned row = 0; row < 2; ++row) {
        unsigned bits = (0x8000 | code) ^ (row ? 0xb6db : 0);
        for (unsigned i = 0; i < 16; ++i) if (bits & (1u << i))
            CGContextFillRect(ctx, CGRectMake(35 + 26 * i, row ? 24 : 436, 20, 20));
    }
    auto draw = [&](NSString *text, int y, CGFloat size) {
        auto font = CTFontCreateWithName(CFSTR("PingFangSC-Medium"), size, nullptr);
        NSDictionary *attr = @{(__bridge id)kCTFontAttributeName: (__bridge id)font};
        auto string = [[NSAttributedString alloc] initWithString:text attributes:attr];
        auto line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)string);
        auto w = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr);
        CGContextSetTextPosition(ctx, (480 - w) / 2, y);
        CTLineDraw(line, ctx);
        CFRelease(line);
        CFRelease(font);
    };
    draw(photos ? @"森林步道" : @"沿江书屋", 327, 36);
    draw(phrase(photos, code), 220, 54);
    draw(photos ? @"周六上午九点" : @"周三下午三点", 123, 30);
    auto image = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    if (!image) return false;
    auto data = [NSMutableData data];
    auto dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)data, CFSTR("public.png"), 1, nullptr);
    if (!dst) { CGImageRelease(image); return false; }
    CGImageDestinationAddImage(dst, image, nullptr);
    CGImageRelease(image);
    bool ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
    if (!ok) return false;

    // Decode the actual PNG at the detector's resolution. Wrong batch and
    // corrupted upper/lower code pairs must not identify this input.
    auto source = CGImageSourceCreateWithData((__bridge CFDataRef)data, nullptr);
    if (!source) return false;
    image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    CFRelease(source);
    if (!image) return false;
    rgb = CGColorSpaceCreateDeviceRGB();
    ctx = CGBitmapContextCreate(nullptr, 480, 480, 8, 480 * 4, rgb, flags);
    CGColorSpaceRelease(rgb);
    if (!ctx) { CGImageRelease(image); return false; }
    CGContextDrawImage(ctx, CGRectMake(0, 0, 480, 480), image);
    CGImageRelease(image);
    auto *pixels = static_cast<uint8_t *>(CGBitmapContextGetData(ctx));
    ok = opd_card::match(pixels, base) == code && !opd_card::match(pixels, base < 5000 ? 8000 : 1000);
    for (int y = 31; y <= 35; ++y)
        for (int x = 43; x <= 47; ++x) pixels[(y * 480 + x) * 4 + 1] ^= 255;
    ok = ok && !opd_card::match(pixels, base);
    CGContextRelease(ctx);
    return ok && [data writeToFile:path options:NSDataWritingWithoutOverwriting error:nil];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[1], "generate")) {
            NSString *dir = [NSString stringWithUTF8String:argv[2]];
            unsigned base = 1000 + arc4random_uniform(8992);
            for (unsigned n = 1; n <= 8; ++n) {
                NSString *file = [NSString stringWithFormat:@"%@-%u-%u.png",
                    n <= 4 ? @"Preview" : @"Photos", (n - 1) % 4 + 1, base + n];
                if (!card([dir stringByAppendingPathComponent:file], base, n)) return 1;
            }
            printf("%u\n", base);
            return 0;
        }
        if (argc == 2 && !strcmp(argv[1], "mark")) {
            printf("%ld\n", (long)NSPasteboard.generalPasteboard.changeCount);
            return 0;
        }
        if (argc == 5 && !strcmp(argv[1], "verify")) {
            bool photos = !strcmp(argv[2], "Photos");
            if (!photos && strcmp(argv[2], "Preview")) return 64;
            auto expected = photos ? @"com.apple.Photos" : @"com.apple.Preview";
            auto front = NSWorkspace.sharedWorkspace.frontmostApplication;
            if (![front.bundleIdentifier isEqual:expected]) {
                fprintf(stderr, "Expected %s in foreground\n", argv[2]);
                return 1;
            }
            auto pb = NSPasteboard.generalPasteboard;
            if (pb.changeCount == atol(argv[4])) {
                fprintf(stderr, "%s: no new Copy since the measurement started\n", argv[2]);
                return 1;
            }
            NSString *value = [pb stringForType:NSPasteboardTypeString];
            auto clean = [value stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
            if (![clean isEqual:phrase(photos, unsigned(atoi(argv[3])))]) {
                fprintf(stderr, "%s: copied text does not match card %s\n", argv[2], argv[3]);
                return 1;
            }
            printf("Native Copy matched: app=%s pid=%d card=%s\n", argv[2], front.processIdentifier, argv[3]);
            return 0;
        }
        fprintf(stderr, "usage: opd-ane-cards generate DIR | mark | verify Preview|Photos CODE CHANGE_COUNT\n");
        return 64;
    }
}
