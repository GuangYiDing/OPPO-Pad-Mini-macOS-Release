// SPDX-License-Identifier: BSD-2-Clause
// Build-time artwork only. Render each iconset scale directly, with fewer
// keycaps at Finder's smallest sizes. Coordinates use a 1024 pt artboard.
#import <AppKit/AppKit.h>
#include <initializer_list>

static NSColor *ink(unsigned rgb, double a = 1) {
    return [NSColor colorWithSRGBRed:(rgb >> 16) / 255.0
                               green:((rgb >> 8) & 255) / 255.0
                                blue:(rgb & 255) / 255.0
                               alpha:a];
}
static NSBezierPath *box(double x, double y, double w, double h, double r) {
    return [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(x, y, w, h) xRadius:r yRadius:r];
}
static void fill(NSBezierPath *path, NSColor *color) {
    [color setFill];
    [path fill];
}
static void gradient(NSBezierPath *path, unsigned top, unsigned bottom, double angle = 90) {
    [[[NSGradient alloc] initWithStartingColor:ink(top) endingColor:ink(bottom)] drawInBezierPath:path
                                                                                            angle:angle];
}
static void shade(NSBezierPath *path, double y, double blur, double alpha) {
    [NSGraphicsContext saveGraphicsState];
    NSShadow *shadow = [NSShadow new];
    shadow.shadowColor = ink(0x090932, alpha);
    shadow.shadowBlurRadius = blur;
    shadow.shadowOffset = NSMakeSize(0, -y);
    [shadow set];
    fill(path, ink(0x201764));
    [NSGraphicsContext restoreGraphicsState];
}
static void render(int pixels) {
    bool tiny = pixels <= 32;
    double scale = pixels / 1024.;
    auto base = box(100, 100, 824, 824, 186);
    shade(base, 13 * scale, 25 * scale, .32);
    NSGradient *sky =
        [[NSGradient alloc] initWithColors:@[ ink(0x50ebfd), ink(0x1187fa), ink(0x4335d8), ink(0x952ff4) ]];
    [sky drawInBezierPath:base angle:61];
    [NSGraphicsContext saveGraphicsState];
    [base addClip];
    NSGradient *glow = [[NSGradient alloc] initWithStartingColor:ink(0xce82ff, .78)
                                                     endingColor:ink(0x9742ff, 0)];
    [glow drawFromCenter:NSMakePoint(830, 890) radius:0 toCenter:NSMakePoint(830, 890) radius:525 options:0];
    [ink(0xffffff, .42) setStroke];
    base.lineWidth = 10;
    [base stroke];
    [NSGraphicsContext restoreGraphicsState];

    auto deck = box(180, 250, 664, 524, 66);
    shade(deck, 24 * scale, 35 * scale, .5);
    gradient(deck, 0xf8ffff, 0xabbef9);
    gradient(box(180, 245, 664, 514, 66), 0xffffff, 0xd6e7ff);
    int rows = tiny ? 3 : 6;
    double gap = tiny ? 24 : 10;
    double pitch = (266 + gap) / rows;
    for (int row = 0; row < rows; ++row) {
        bool space = row == rows - 1;
        int count = space ? (tiny ? 3 : 7) : (tiny ? 6 : 12);
        double width = (578 + gap) / (space ? count + (tiny ? 2 : 5) : count);
        double x = 223;
        for (int key = 0; key < count; ++key) {
            double unit = width;
            if (space && key == count / 2)
                unit *= (tiny ? 3 : 6);
            if (!tiny && !space && row >= 2) {
                double offset = (row - 1) * 4;
                if (key == 0)
                    unit += offset;
                if (key == count - 1)
                    unit -= offset;
            }
            auto cap = box(x, 291 + row * pitch, unit - gap, pitch - gap, tiny ? 14 : 8);
            fill(cap, ink(row == 0 && key == 0 ? 0x0bafff : 0x2841ae));
            x += unit;
        }
    }
    gradient(box(352, 586, 320, 145, 24), 0x708fe1, 0xa5bff9);
    gradient(box(357, 592, 310, 134, 19), 0xb7ceff, 0xd9e9ff);

    // Pointer overlaps the pad and tile edge, with a dark keyline at 16 pt.
    NSBezierPath *cursor = [NSBezierPath bezierPath];
    [cursor moveToPoint:NSMakePoint(590, 535)];
    for (NSPoint p : {NSMakePoint(872, 709), NSMakePoint(767, 733), NSMakePoint(842, 844),
                      NSMakePoint(773, 888), NSMakePoint(699, 775), NSMakePoint(635, 862)})
        [cursor lineToPoint:p];
    [cursor closePath];
    cursor.lineJoinStyle = NSLineJoinStyleRound;
    cursor.lineWidth = tiny ? 66 : 40;
    [NSGraphicsContext saveGraphicsState];
    NSShadow *shadow = [NSShadow new];
    shadow.shadowColor = ink(0x110644, .54);
    shadow.shadowBlurRadius = 18 * scale;
    shadow.shadowOffset = NSMakeSize(0, -10 * scale);
    [shadow set];
    [ink(0x162166) setStroke];
    [cursor stroke];
    [NSGraphicsContext restoreGraphicsState];
    gradient(cursor, 0xffffff, 0xcbeaff);
    cursor.lineWidth = 6;
    [ink(0xffffff) setStroke];
    [cursor stroke];
}
int main(int argc, char **argv) {
    if (argc != 2)
        return 1;
    for (int size : {16, 32, 128, 256, 512})
        for (int factor : {1, 2})
            @autoreleasepool {
                int n = size * factor;
                NSBitmapImageRep *image =
                    [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr
                                                            pixelsWide:n
                                                            pixelsHigh:n
                                                         bitsPerSample:8
                                                       samplesPerPixel:4
                                                              hasAlpha:YES
                                                              isPlanar:NO
                                                        colorSpaceName:NSCalibratedRGBColorSpace
                                                           bytesPerRow:0
                                                          bitsPerPixel:0];
                auto context = [NSGraphicsContext graphicsContextWithBitmapImageRep:image];
                if (!context)
                    return 2;
                [NSGraphicsContext saveGraphicsState];
                NSGraphicsContext.currentContext = context;
                CGContextTranslateCTM(context.CGContext, 0, n);
                CGContextScaleCTM(context.CGContext, n / 1024., -n / 1024.);
                render(n);
                [NSGraphicsContext restoreGraphicsState];
                NSString *file = [NSString
                    stringWithFormat:@"%s/icon_%dx%d%@.png", argv[1], size, size, factor == 2 ? @"@2x" : @""];
                if (![[image representationUsingType:NSBitmapImageFileTypePNG
                                          properties:@{}] writeToFile:file atomically:YES])
                    return 3;
            }
}
