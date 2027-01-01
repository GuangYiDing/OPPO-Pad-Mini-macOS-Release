// SPDX-License-Identifier: BSD-2-Clause
// Aqua user session only. No keystroke recording, network access or global event taps.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <ApplicationServices/ApplicationServices.h>
#import <AVFoundation/AVFoundation.h>
#include <vector>
#include <algorithm>
#include <cassert>
#include "Opd2515KbdProto.h"
using namespace opd2515_kbd;
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <cstdio>
#include "TouchControl.h"
#include "Policy.h"
#include <fcntl.h>
#include <sys/stat.h>
using namespace opd_desktop;
#include "Sources.inc"
static NSString *folder() {
    return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/OPDDesktop"];
}
static NSString *file(NSString *name) { return [folder() stringByAppendingPathComponent:name]; }
static NSString *readStatus(const char *key) {
    char b[2048] = {};
    size_t n = sizeof(b) - 1;
    if (sysctlbyname(key, b, &n, NULL, 0) != 0)
        return @"";
    return [NSString stringWithUTF8String:b] ?: @"";
}
static void mark(NSString *state) {
    // Only lifecycle transitions, never the content of keyboard input.
    NSString *p = file(@"events.txt");
    NSString *s = [NSString stringWithContentsOfFile:p encoding:NSUTF8StringEncoding error:nil] ?: @"";
    if (s.length > 4800)
        s = [s substringFromIndex:s.length - 3200];
    [[s stringByAppendingFormat:@"%ld %@\n", (long)time(NULL), state] writeToFile:p
                                                                       atomically:YES
                                                                         encoding:NSUTF8StringEncoding
                                                                            error:nil];
}
static void post(NSString *name, NSString *arg) {
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:[@"org.unixnu." stringByAppendingString:name]
                      object:arg
                    userInfo:nil
          deliverImmediately:YES];
}
static void kb(NSString *s) { post(@"opdkbd.Command", s); }
static IOHIDDeviceRef hid;
static bool connect() {
    if (hid)
        return true;
    auto c = control();
    if (!c)
        return false;
    hid = IOHIDDeviceCreate(kCFAllocatorDefault, c);
    IOObjectRelease(c);
    if (hid && IOHIDDeviceOpen(hid, 0) != kIOReturnSuccess) {
        CFRelease(hid);
        hid = nullptr;
    }
    return hid != nullptr;
}
static void disconnect() {
    if (hid) {
        IOHIDDeviceClose(hid, 0);
        CFRelease(hid);
        hid = nullptr;
    }
}
static bool sendPacket(uint8_t *p) {
    if (!connect())
        return false;
    if (IOHIDDeviceSetReport(hid, kIOHIDReportTypeFeature, kKbdInjectReportId, p, kKbdInjectReportLen) == 0)
        return true;
    if (IOHIDDeviceSetReport(hid, kIOHIDReportTypeFeature, kKbdInjectReportId, p + 1,
                             kKbdInjectReportLen - 1) == 0)
        return true;
    disconnect();
    return false;
}
// AppKit screens start at bottom-left, HID logical coordinates at top-left.
struct Surface {
    NSRect keyboard, pad;
    double split;
};
static Surface surface(NSRect frame) {
    CGFloat h = round(frame.size.height * .66);
    NSRect k = frame, p = frame;
    p.size.height -= h;
    k.origin.y = NSMaxY(p);
    k.size.height = h;
    return {k, p, h / frame.size.height};
}
static KbdDirectRect keyZone(double split, int degrees) {
    return split <= 0 ? KbdDirectRect{} : logicalRectToSensorRect({0, 0, 1, split}, degrees);
}
static bool direct(double split, int degrees) {
    uint8_t p[kKbdInjectReportLen];
    KbdDirectRect r = keyZone(split, degrees);
    encodeKbdSetDirectRect(r, (degrees / 90) & 3, p);
    return sendPacket(p);
}
static bool keys(int mods, const uint8_t *codes, int n) {
    uint8_t p[kKbdInjectReportLen];
    encodeKbdSetKeyState(mods, codes, n, p);
    return sendPacket(p);
}
struct Key {
    NSString *label;
    int usage;
    CGFloat units = 1;
    NSString *upper = nil;
};
using Row = std::vector<Key>;
static std::vector<Row> layout() {
    Row fn = {{@"esc", 41, 1.5}};
    for (int i = 0; i < 12; i++)
        fn.push_back({[NSString stringWithFormat:@"F%d", i + 1], 58 + i});
    fn.push_back({@"收起", kHideKey, 1.5});
    Row num = {{@"`", 53, 1, @"~"}};
    for (int i = 0; i < 10; i++)
        num.push_back({[@"1234567890" substringWithRange:NSMakeRange(i, 1)], 30 + i, 1,
                       [@"!@#$%^&*()" substringWithRange:NSMakeRange(i, 1)]});
    num.insert(num.end(), {{@"-", 45, 1, @"_"}, {@"=", 46, 1, @"+"}, {@"delete", 42, 2}});
    Row q = {{@"tab", 43, 1.5}}, a = {{@"caps lock", 57, 1.75}}, z = {{@"shift", 225, 2.25}};
    auto letters = [](Row &row, NSString *s) {
        for (NSUInteger i = 0; i < s.length; i++)
            row.push_back({[s substringWithRange:NSMakeRange(i, 1)], int([s characterAtIndex:i]) - 'A' + 4});
    };
    letters(q, @"QWERTYUIOP");
    letters(a, @"ASDFGHJKL");
    letters(z, @"ZXCVBNM");
    q.insert(q.end(), {{@"[", 47, 1, @"{"}, {@"]", 48, 1, @"}"}, {@"\\", 49, 1.5, @"|"}});
    a.insert(a.end(), {{@";", 51, 1, @":"}, {@"'", 52, 1, @"\""}, {@"return", 40, 2.25}});
    z.insert(z.end(), {{@",", 54, 1, @"<"}, {@".", 55, 1, @">"}, {@"/", 56, 1, @"?"}, {@"shift", 229, 2.75}});
    Row bottom = {{@"中 / 英", kLanguageKey, 1},
                  {@"control", 224, 1},
                  {@"option", 226, 1},
                  {@"command", 227, 1.25},
                  {@"", 44, 5.25},
                  {@"command", 231, 1.25},
                  {@"option", 230, 1.25},
                  {@"←", 80},
                  {@"↑", 82},
                  {@"↓", 81, 0},
                  {@"→", 79}};
    return {fn, num, q, a, z, bottom};
}
static bool modifier(int u) { return u >= 224 && u <= 231; }
static int modBit(int u) { return 1 << (u - 224); }
static NSColor *color(int rgb) {
    return [NSColor colorWithSRGBRed:(rgb >> 16) / 255.
                               green:(rgb >> 8 & 255) / 255.
                                blue:(rgb & 255) / 255.
                               alpha:1];
}
static void tile(NSRect f, int rgb, double radius) {
    [color(rgb) setFill];
    [[NSBezierPath bezierPathWithRoundedRect:f xRadius:radius yRadius:radius] fill];
}
static void label(NSString *s, NSRect f, CGFloat sz, int rgb, CGFloat weight = NSFontWeightMedium) {
    NSDictionary *attrs = @{
        NSFontAttributeName : [NSFont systemFontOfSize:sz weight:weight],
        NSForegroundColorAttributeName : color(rgb)
    };
    NSSize size = [s sizeWithAttributes:attrs];
    [s drawAtPoint:NSMakePoint(round(NSMidX(f) - size.width / 2), round(NSMidY(f) - size.height / 2))
        withAttributes:attrs];
}
// One physical key grid drives both drawing and finger hit testing.
struct KeyCell {
    Key key;
    NSRect box;
    int row;
};
static std::vector<KeyCell> grid(const std::vector<Row> &rows, NSSize size) {
    CGFloat scale = size.width / 1008., mx = 12 * scale, my = 12 * scale;
    CGFloat step = (size.width - 2 * mx) / 15, line = (size.height - 2 * my) / 5.83;
    std::vector<KeyCell> cells;
    cells.reserve(78);
    for (int i = 0; i < 6; i++) {
        CGFloat x = mx, y = my + (i ? i - .17 : 0) * line;
        for (const Key &k : rows[i]) {
            NSRect b = NSMakeRect(x, y, k.units * step, line * (i ? 1 : .83));
            if (k.usage >= 79 && k.usage <= 82) {
                // Half-height inverted T. Up and down share one column.
                if (k.usage == 81) {
                    b.origin.x -= step;
                    b.size.width = step;
                }
                b.size.height *= .5;
                if (k.usage != 82)
                    b.origin.y += b.size.height;
            }
            cells.push_back({k, b, i});
            x += k.units * step;
        }
        assert(fabs(x - (size.width - mx)) < .01);
    }
    return cells;
}
static int hit(const std::vector<KeyCell> &cells, NSPoint p) {
    for (const auto &c : cells)
        if (NSPointInRect(p, c.box))
            return c.key.usage;
    return 0;
}
static void paintKey(const KeyCell &c, CGFloat s, BOOL lit, int held, int selected, NSString *status) {
    const Key &k = c.key;
    int u = k.usage;
    bool arrow = u >= 79 && u <= 82;
    NSRect f = NSInsetRect(c.box, 2.15 * s, (arrow ? 1.8 : 2.15) * s);
    CGFloat radius = (arrow ? 5.2 : 7.8) * s;
    tile(NSInsetRect(NSOffsetRect(f, 0, s), -s, -1.1 * s), 0x101115, radius + s);
    if (lit) {
        f = NSInsetRect(f, -1.1 * s, .45 * s);
        f.origin.y += 1.2 * s;
        tile(NSInsetRect(f, -s, -s), 0x6aaeff, radius + s);
    }
    tile(f, lit ? 0xffffff : 0x505258, radius);
    f.origin.y += s;
    f.size.height -= s;
    tile(f, lit ? 0xbadfff : 0x25272c, radius);
    int fg = lit ? 0x122641 : 0xf8f8fa;
    if (k.upper) {
        NSRect a = f, b = f;
        a.size.height *= .46;
        b.origin.y += a.size.height;
        b.size.height -= a.size.height;
        label(k.upper, NSOffsetRect(a, 0, 1 * s), 16 * s, (held & 34) && !lit ? 0x91c5ff : fg);
        label(k.label, NSOffsetRect(b, 0, -1 * s), 18 * s, fg);
    } else if (modifier(u) && u != 225 && u != 229) {
        NSString *sym = (u == 224) ? @"⌃" : ((u == 226 || u == 230) ? @"⌥" : @"⌘");
        NSRect t = f;
        t.size.height = f.size.height * .52;
        t.size.width = f.size.width * .46;
        if (u >= 228)
            t.origin.x = NSMaxX(f) - t.size.width;
        label(sym, t, 17 * s, fg);
        NSRect b = f;
        b.origin.y = NSMaxY(f) - 22 * s;
        b.size.height = 20 * s;
        label(k.label, b, 11.6 * s, fg);
    } else if (u == kLanguageKey) {
        // One full-size hit target. The tint reflects the observed source only.
        label(@"◎", NSOffsetRect(f, 0, -11 * s), 20 * s, fg);
        NSRect line = NSOffsetRect(f, 0, 13 * s);
        label(@"/", line, 12 * s, lit ? fg : 0x939aa4);
        for (int code : {kPinyin, kABC}) {
            NSRect badge = NSMakeRect(NSMidX(line) + (code == kPinyin ? -24 : 4) * s, NSMidY(line) - 10 * s,
                                      20 * s, 20 * s);
            if (selected == code)
                tile(badge, 0x1266ba, 5 * s);
            label(code == kPinyin ? @"中" : @"英", badge, 13 * s, selected == code ? 0xffffff : fg,
                  NSFontWeightSemibold);
        }
    } else if (u == 44) {
        [NSGraphicsContext saveGraphicsState];
        NSRectClip(NSInsetRect(f, 6 * s, 0));
        label(status, f, 14 * s, lit ? fg : 0xc7d4e3);
        [NSGraphicsContext restoreGraphicsState];
    } else if (u == 41 || u == 43 || u == 57 || u == 225 || u == 229 || u == 40 || u == 42) {
        BOOL right = u == 229 || u == 40 || u == 42;
        NSRect b = f;
        b.size.width = (u == 57 ? 80 : u == 41 || u == 43 ? 40 : 61) * s;
        b.origin.x = right ? NSMaxX(f) - b.size.width - 5 * s : NSMinX(f) + 5 * s;
        if (u != 41) {
            b.origin.y = NSMaxY(f) - 27 * s;
            b.size.height = 23 * s;
        }
        label(k.label, b, 14 * s, fg);
        if (u == 57)
            tile(NSMakeRect(f.origin.x + 13 * s, f.origin.y + 10 * s, 5 * s, 5 * s), lit ? fg : 0x101115,
                 2.5 * s);
    } else {
        label(k.label, f, (arrow ? 17 : c.row == 0 ? 14 : 22) * s, fg);
        if (u == 9 || u == 13)
            tile(NSMakeRect(NSMidX(f) - 6 * s, NSMaxY(f) - 8 * s, 12 * s, 1.6 * s), 0x767981, s);
    }
}
static void drawBoard(const std::vector<KeyCell> &cells, NSRect f, int held, NSArray<NSNumber *> *active,
                      int selected, NSString *status) {
    CGFloat scale = f.size.width / 1008.;
    [color(0x555861) setFill];
    NSRectFill(f);
    tile(NSInsetRect(f, 9 * scale, 7 * scale), 0x36383e, 13 * scale);
    tile(NSInsetRect(f, 10 * scale, 8 * scale), 0x17181c, 12 * scale);
    for (const KeyCell &c : cells) {
        int u = c.key.usage;
        paintKey(c, scale, [active containsObject:@(u)] || (modifier(u) && (held & modBit(u))), held,
                 selected, status);
    }
}
static void drawPad(NSRect f) {
    CGFloat s = f.size.width / 1008.;
    [color(0x555861) setFill];
    NSRectFill(f);
    // An inset, centered guide. Keep the entire bottom area usable for gestures.
    NSRect b = NSInsetRect(f, round(f.size.width * .245), 10 * s);
    tile(NSOffsetRect(b, 0, -s), 0x81858e, 13 * s);
    tile(b, 0x282a31, 13 * s);
    tile(NSInsetRect(b, 1.5 * s, 1.5 * s), 0x60636c, 11.5 * s);
}
// A short, unpitched key click, synthesized once. No microphone or audio capture.
static NSData *clickData(bool heavy) {
    const int rate = 44100, samples = heavy ? 1544 : 1103;
    NSMutableData *d = [NSMutableData dataWithLength:44 + 2 * samples];
    auto b = (uint8_t *)d.mutableBytes;
    auto put16 = [&](int at, uint16_t x) { memcpy(b + at, &x, 2); };
    auto put32 = [&](int at, uint32_t x) { memcpy(b + at, &x, 4); };
    memcpy(b, "RIFF", 4);
    put32(4, 36 + 2 * samples);
    memcpy(b + 8, "WAVEfmt ", 8);
    put32(16, 16);
    put16(20, 1);
    put16(22, 1);
    put32(24, rate);
    put32(28, 2 * rate);
    put16(32, 2);
    put16(34, 16);
    memcpy(b + 36, "data", 4);
    put32(40, 2 * samples);
    uint32_t seed = 65737;
    double low = 0, mid = 0;
    for (int i = 0; i < samples; i++) {
        seed = seed * 1664525u + 1013904223u;
        double noise = (seed >> 8) / 8388608. - 1.;
        mid += (noise - mid) * (heavy ? .26 : .42);
        low += (mid - low) * .09;
        double x = i / double(rate);
        double e = exp(-x * (heavy ? 180 : 250)) * (1. - exp(-x * 7500.));
        if (x > .008)
            e += .29 * exp(-(x - .008) * 400);
        put16(44 + i * 2, (int16_t)std::clamp((mid - low) * e * 24000., -30000., 30000.));
    }
    return d;
}
@interface Clicks : NSObject
- (void)playHeavy:(BOOL)heavy;
- (void)prepare;
- (void)stop;
@end
@implementation Clicks {
    dispatch_queue_t q;
    NSArray<AVAudioPlayer *> *pool;
    unsigned cursor;
    BOOL enabled;
    double lastCheck;
}
- (instancetype)init {
    if ((self = [super init]))
        q = dispatch_queue_create("local.opd2515.desktop.clicks", DISPATCH_QUEUE_SERIAL);
    return self;
}
- (void)prepare {
    dispatch_async(q, ^{
        self->lastCheck = 0;
        if (self->pool)
            return;
        NSMutableArray *a = [NSMutableArray array];
        for (int i = 0; i < 4; i++) {
            AVAudioPlayer *p = [[AVAudioPlayer alloc] initWithData:clickData(i % 2) error:nil];
            if (!p)
                return;
            p.volume = .35;
            [a addObject:p];
        }
        self->pool = [a copy];
    });
}
- (void)playHeavy:(BOOL)heavy {
    dispatch_async(q, ^{
        double t = NSProcessInfo.processInfo.systemUptime;
        if (t - self->lastCheck > 1.5 || !self->lastCheck) {
            NSNumber *pref = [NSUserDefaults.standardUserDefaults
                persistentDomainForName:@"org.unixnu.OPDTouchControl"][@"KbdKeySoundEnabled"];
            self->enabled = !pref || pref.boolValue;
            self->lastCheck = t;
        }
        if (!self->enabled || !self->pool)
            return;
        AVAudioPlayer *p = self->pool[(self->cursor++ % 2) * 2 + (heavy ? 1 : 0)];
        p.currentTime = 0;
        [p play];
    });
}
- (void)stop {
    dispatch_async(q, ^{
        for (AVAudioPlayer *p in self->pool)
            [p stop];
        self->pool = nil;
    });
}
@end

@interface Deck : NSView
@property(copy) void (^dismiss)(void);
- (void)resetInput;
- (void)startFeedback;
- (void)stopFeedback;
- (void)pulse;
@end
@implementation Deck {
    std::vector<Row> rows;
    NSMutableDictionary<id<NSCopying>, NSNumber *> *down;
    NSMutableSet *chorded;
    NSMutableArray *pressOrder;
    int sticky, carried;
    double lastTouch, lastDirect;
    BOOL failed;
    Clicks *clicks;
    NSMutableDictionary<NSNumber *, NSNumber *> *flashes;
    unsigned long token;
    SourceState source;
    NSString *sourceStatus;
    NSString *warning;
    BOOL trackingSources;
}
- (instancetype)initWithFrame:(NSRect)f {
    if ((self = [super initWithFrame:f])) {
        rows = layout();
        clicks = [Clicks new];
        flashes = [NSMutableDictionary dictionary];
        down = [NSMutableDictionary dictionary];
        chorded = [NSMutableSet set];
        pressOrder = [NSMutableArray array];
        self.allowedTouchTypes = NSTouchTypeMaskDirect;
        self.wantsRestingTouches = YES;
    }
    return self;
}
- (BOOL)isFlipped {
    return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)e {
    return YES;
}
- (BOOL)acceptsFirstResponder {
    return NO;
}
- (BOOL)needsPanelToBecomeKey {
    return NO;
}
- (int)drawOrHit:(NSPoint)p draw:(BOOL)draw {
    auto cells = grid(rows, self.bounds.size);
    if (!draw)
        return hit(cells, p);
    int held = sticky | carried;
    for (NSNumber *n in down.allValues)
        if (modifier(n.intValue))
            held |= modBit(n.intValue);
    drawBoard(cells, self.bounds, held, [down.allValues arrayByAddingObjectsFromArray:flashes.allKeys],
              source.current, sourceStatus);
    return 0;
}
- (void)drawRect:(NSRect)r {
    [self drawOrHit:NSZeroPoint draw:YES];
}
- (KeyReport)report {
    KeyReport report;
    for (id key in pressOrder)
        report.add(down[key].intValue);
    return report;
}
- (void)emit {
    auto report = [self report];
    if (!report.count)
        carried = 0;
    if (!keys(report.mods | carried, report.codes, report.count))
        failed = YES;
    self.needsDisplay = YES;
}
- (void)refreshSource:(NSNotification *)note {
    if (!trackingSources)
        return;
    double now = NSProcessInfo.processInfo.systemUptime;
    NSString *name;
    int previous = source.current;
    int retry = source.observe(currentSource(&name), now);
    NSString *status =
        now < source.warningUntil ? [NSString stringWithFormat:@"%@ · %@", name, warning] : name;
    if (previous != source.current || ![sourceStatus isEqualToString:status]) {
        sourceStatus = status;
        self.needsDisplay = YES;
    }
    if (retry)
        inspectOrSelectSource(retry);
}
- (void)toggleSource {
    if (!trackingSources || !self.window.isVisible)
        return;
    [self refreshSource:nil];
    int key = source.next();
    source.request(key, NSProcessInfo.processInfo.systemUptime);
    warning = @"切换未生效";
    if (source.current != key) {
        auto list = inspectOrSelectSource(key);
        if (!(key == kPinyin ? list.pinyin : list.abc)) {
            warning = key == kPinyin ? @"请添加简体拼音" : @"请添加 ABC";
            source.deadline = 0;
        }
    }
    [self refreshSource:nil];
}
- (void)startFeedback {
    trackingSources = YES;
    for (NSString *name in @[
             (__bridge NSString *)kTISNotifySelectedKeyboardInputSourceChanged,
             (__bridge NSString *)kTISNotifyEnabledKeyboardInputSourcesChanged
         ])
        [NSDistributedNotificationCenter.defaultCenter
                   addObserver:self
                      selector:@selector(refreshSource:)
                          name:name
                        object:nil
            suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
    [self refreshSource:nil];
    [clicks prepare];
}
- (void)stopFeedback {
    trackingSources = NO;
    [NSDistributedNotificationCenter.defaultCenter removeObserver:self];
    source = {};
    sourceStatus = nil;
    [flashes removeAllObjects];
    [clicks stop];
}
- (void)feedback:(int)u {
    [clicks playHeavy:u == 40 || u == 42 || u == 44 || modifier(u)];
    NSNumber *stamp = @(++token);
    flashes[@(u)] = stamp;
    self.needsDisplay = YES;
    // Visual persistence is independent of HID release, even on very quick taps.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 130 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (self->flashes[@(u)] == stamp) {
            [self->flashes removeObjectForKey:@(u)];
            self.needsDisplay = YES;
        }
    });
}
- (void)press:(id<NSCopying>)ident point:(NSPoint)pt {
    if (down[ident])
        return;
    int u = [self drawOrHit:pt draw:NO];
    if (!u)
        return;
    if (u == kHideKey || u == kLanguageKey) {
        if (!down.count) {
            down[ident] = @(u);
            lastTouch = NSProcessInfo.processInfo.systemUptime;
            [self feedback:u];
        }
        return;
    }
    if (down.count && !pressOrder.count)
        return;
    auto proposed = [self report];
    if (!proposed.add(u))
        return;
    [pressOrder addObject:ident];
    [self feedback:u];
    down[ident] = @(u);
    lastTouch = NSProcessInfo.processInfo.systemUptime;
    if (proposed.modifierOverlapsKey(u))
        [chorded addObject:ident];
    if (!modifier(u)) {
        carried |= sticky;
        sticky = 0;
        for (id key in down)
            if (modifier(down[key].intValue))
                [chorded addObject:key];
    }
    [self emit];
}
- (void)releaseContact:(id<NSCopying>)ident cancel:(BOOL)cancel {
    int u = down[ident].intValue;
    if (!u)
        return;
    if (u == kHideKey || u == kLanguageKey) {
        [down removeObjectForKey:ident];
        self.needsDisplay = YES;
        if (u == kLanguageKey) {
            if (!cancel) {
                sticky = 0;
                [self toggleSource];
            }
            return;
        }
        if (!cancel)
            dispatch_async(dispatch_get_main_queue(), ^{
                if (self.window.isVisible)
                    self.dismiss();
            });
        return;
    }
    if (modifier(u) && !cancel && ![chorded containsObject:ident])
        sticky ^= modBit(u);
    [pressOrder removeObject:ident];
    [chorded removeObject:ident];
    [down removeObjectForKey:ident];
    [self emit];
}
- (void)resetInput {
    [pressOrder removeAllObjects];
    [down removeAllObjects];
    [chorded removeAllObjects];
    sticky = carried = 0;
    [self emit];
}
- (void)pulse {
    // Also reconcile missed notifications on the existing visible-deck timer.
    [self refreshSource:nil];
    if (failed) {
        failed = NO;
        [self resetInput];
        return;
    }
    if (!down.count)
        return;
    if (NSProcessInfo.processInfo.systemUptime - lastTouch > 8)
        [self resetInput];
    else if (pressOrder.count)
        [self emit];
}
- (void)touchesBeganWithEvent:(NSEvent *)e {
    lastDirect = NSProcessInfo.processInfo.systemUptime;
    for (int mods = 1; mods >= 0; mods--)
        for (NSTouch *t in [e touchesMatchingPhase:NSTouchPhaseBegan inView:self]) {
            NSPoint p = [t locationInView:self];
            if (modifier([self drawOrHit:p draw:NO]) == mods)
                [self press:t.identity point:p];
        }
}
- (void)touchesEndedWithEvent:(NSEvent *)e {
    lastDirect = NSProcessInfo.processInfo.systemUptime;
    for (NSTouch *t in [e touchesMatchingPhase:NSTouchPhaseEnded inView:self])
        [self releaseContact:t.identity cancel:NO];
}
- (void)touchesCancelledWithEvent:(NSEvent *)e {
    [self resetInput];
}
- (void)mouseDown:(NSEvent *)e {
    if (NSProcessInfo.processInfo.systemUptime - lastDirect > .35)
        [self press:@"mouse" point:[self convertPoint:e.locationInWindow fromView:nil]];
}
- (void)mouseUp:(NSEvent *)e {
    [self releaseContact:@"mouse" cancel:NO];
}
@end
@interface Pad : NSView
@end
@implementation Pad
- (void)drawRect:(NSRect)r {
    drawPad(self.bounds);
}
@end
@interface Panel : NSPanel
@end
@implementation Panel
// Keep a borderless panel aligned with its HID rectangle, including under the menu bar.
- (NSRect)constrainFrameRect:(NSRect)frame toScreen:(NSScreen *)screen {
    return frame;
}
- (BOOL)canBecomeKey {
    return NO;
}
- (BOOL)canBecomeMain {
    return NO;
}
@end
static Panel *panel(NSView *view) {
    Panel *p =
        [[Panel alloc] initWithContentRect:view.frame
                                 styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                   backing:NSBackingStoreBuffered
                                     defer:NO];
    p.hidesOnDeactivate = NO;
    p.becomesKeyOnlyIfNeeded = YES;
    p.movable = NO;
    p.releasedWhenClosed = NO;
    p.hasShadow = NO;
    p.level = NSPopUpMenuWindowLevel;
    p.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                           NSWindowCollectionBehaviorFullScreenAuxiliary |
                           NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
    p.contentView = view;
    p.animationBehavior = NSWindowAnimationBehaviorNone;
    return p;
}
static bool unlocked() {
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    return
        [session[@"kCGSSessionOnConsoleKey"] boolValue] && ![session[@"CGSSessionScreenIsLocked"] boolValue];
}
static int mode() {
    io_service_t c = control();
    if (!c)
        return -1;
    int m = number(c, CFSTR("Opd2515TouchMode"));
    IOObjectRelease(c);
    return m;
}
static CGDirectDisplayID ident(NSScreen *s) {
    return [s.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
}
static NSScreen *internal() {
    for (NSScreen *s in NSScreen.screens)
        if (CGDisplayIsBuiltin(ident(s)))
            return s;
    for (NSScreen *s in NSScreen.screens) {
        CGDisplayModeRef m = CGDisplayCopyDisplayMode(ident(s));
        if (!m)
            continue;
        int w = (int)CGDisplayModeGetPixelWidth(m), h = (int)CGDisplayModeGetPixelHeight(m);
        CGDisplayModeRelease(m);
        if (std::min(w, h) == 1680 && std::max(w, h) == 2520)
            return s;
    }
    return nil;
}
#include "Windows.inc"
static bool makeMain(CGDirectDisplayID target) {
    if (CGMainDisplayID() == target)
        return true;
    if (!target || NSScreen.screens.count != 2)
        return false;
    CGRect t = CGDisplayBounds(target);
    CGDisplayConfigRef cfg = nullptr;
    if (CGBeginDisplayConfiguration(&cfg))
        return false;
    for (NSScreen *s in NSScreen.screens) {
        auto d = ident(s);
        CGRect f = CGDisplayBounds(d);
        if (CGConfigureDisplayOrigin(cfg, d, lround(f.origin.x - t.origin.x),
                                     lround(f.origin.y - t.origin.y))) {
            CGCancelDisplayConfiguration(cfg);
            return false;
        }
    }
    return CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession) == 0;
}
static bool autoPower;
static bool otg(int v) { return sysctlbyname("kern.opd2515.usb_otg", NULL, NULL, &v, sizeof(v)) == 0; }

static BOOL running() {
    for (NSRunningApplication *a in NSWorkspace.sharedWorkspace.runningApplications)
        if ([a.bundleIdentifier.lowercaseString isEqual:@"org.unixnu.opdtouchcontrol"] ||
            [a.executableURL.lastPathComponent isEqual:@"OPDTouchControl"])
            return YES;
    return NO;
}
static void startControl() {
    NSString *path = @"/Applications/OPDTouchControl.app";
    if (![NSFileManager.defaultManager fileExistsAtPath:path])
        path = [NSHomeDirectory() stringByAppendingPathComponent:@"Applications/OPDTouchControl.app"];
    NSWorkspaceOpenConfiguration *c = [NSWorkspaceOpenConfiguration configuration];
    c.activates = NO;
    [NSWorkspace.sharedWorkspace openApplicationAtURL:[NSURL fileURLWithPath:path]
                                        configuration:c
                                    completionHandler:nil];
}
static int angle(NSScreen *s) { return (int(lround(CGDisplayRotation(ident(s)))) + 360) % 360; }
static void restorePrefs(NSDictionary *st) {
    // Keep auto-rotation suspended until the saved rotation has landed.
    post(@"opdtouch.ToggleRotationLock", @"1");
    post(@"opdtouch.SetMode", [st[@"mode"] stringValue]);
    post(@"opdtouch.SetRotation", [st[@"angle"] stringValue]);

    kb([st[@"auto"] boolValue] ? @"autopopup:on" : @"autopopup:off");
    kb([st[@"double"] boolValue] ? @"doubletap:on" : @"doubletap:off");
    kb([st[@"edge"] boolValue] ? @"capsule:on" : @"capsule:off");
    if ([st[@"shown"] boolValue])
        kb(@"show");
}
static void restoreLock(NSDictionary *st) {
    post(@"opdtouch.ToggleRotationLock", [st[@"lock"] boolValue] ? @"1" : @"0");
}
static void restorePrimary(NSDictionary *st) {
    NSScreen *s = internal();
    if ([st[@"main"] boolValue] && s && NSScreen.screens.count == 2 && !CGDisplayIsInMirrorSet(ident(s)))
        makeMain(ident(s));
}
static NSString *saved() { return file(@"before.plist"); }
static bool beginSnapshot(NSDictionary *st, NSString *path) {
    // Publish a complete file only if there is no prior journal. An
    // unreadable file (including a broken link) may still contain user state.
    NSString *tmp = [path stringByAppendingPathExtension:NSUUID.UUID.UUIDString];
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:st format:NSPropertyListBinaryFormat_v1_0
                                                            options:0 error:nil];
    if (![data writeToFile:tmp options:NSDataWritingWithoutOverwriting error:nil])
        return false;
    bool created = link(tmp.fileSystemRepresentation, path.fileSystemRepresentation) == 0;
    unlink(tmp.fileSystemRepresentation);
    return created;
}
static NSDictionary *loadSnapshot() {
    int fd = open(saved().fileSystemRepresentation, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0)
        return nil;
    struct stat info{};
    char bytes[4096];
    ssize_t count = -1;
    if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_uid == getuid() &&
        info.st_size > 0 && info.st_size <= (off_t)sizeof(bytes))
        count = read(fd, bytes, sizeof(bytes));
    close(fd);
    if (count <= 0 || count != info.st_size)
        return nil;
    NSDictionary *st = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytes:bytes length:count]
                                                                options:NSPropertyListImmutable format:nil error:nil];
    if (![st isKindOfClass:NSDictionary.class])
        return nil;
    for (NSString *key in @[ @"mode", @"angle", @"lock", @"auto", @"double", @"edge", @"shown", @"main" ])
        if (![st[key] isKindOfClass:NSNumber.class])
            return nil;
    int mode = [st[@"mode"] intValue], angle = [st[@"angle"] intValue];
    return (mode == 1 || mode == 4) && angle >= 0 && angle < 360 && angle % 90 == 0 ? st : nil;
}
// The companion publishes UI state in a shared temporary directory. Never
// block on a pipe or follow links. Treat missing or malformed data as unknown.
static bool keyboardVisible() {
    int fd = open("/tmp/opd2515_control_state.json", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st = {};
    char bytes[4096];
    ssize_t size = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() && st.st_size > 0 &&
        st.st_size < sizeof(bytes))
        size = read(fd, bytes, sizeof(bytes));
    close(fd);
    if (size <= 0 || size != st.st_size)
        return false;
    id info = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:bytes length:size]
                                              options:0
                                                error:nil];
    return [info isKindOfClass:NSDictionary.class] &&
           [info[@"keyboardVisible"] isKindOfClass:NSNumber.class] && [info[@"keyboardVisible"] boolValue];
}
static NSDictionary *inputPrefs() {
    NSDictionary *prefs =
        [NSUserDefaults.standardUserDefaults persistentDomainForName:@"org.unixnu.OPDTouchControl"];
    return @{
        @"lock" : prefs[@"RotationLocked"] ?: @NO,
        @"auto" : prefs[@"KbdAutoPopupEnabled"] ?: @YES,
        @"double" : prefs[@"KbdDoubleTapToShowEnabled"] ?: @YES,
        @"edge" : prefs[@"KbdShowEdgeCapsule"] ?: @NO,
    };
}
static NSDictionary *snapshot(NSScreen *screen, int m) {
    NSMutableDictionary *st = [inputPrefs() mutableCopy];
    st[@"mode"] = @(m);
    st[@"angle"] = @(angle(screen));
    st[@"shown"] = @(keyboardVisible());
    st[@"main"] = @(ident(screen) == CGMainDisplayID());
    return st;
}
// Manual collapse leaves the extended display connected. Route only the small
// return control through AppKit; never put a transparent window over the screen.
static NSRect returnFrame(NSRect visible) {
    return NSMakeRect(floor(NSMaxX(visible) - 122), floor(NSMidY(visible) - 27), 112, 54);
}
static int touchAngle() {
    auto dev = control();
    if (!dev)
        return -1;
    int q = number(dev, CFSTR("Opd2515DisplayRotation"));
    IOObjectRelease(dev);
    return (q >= 0 && q < 4) ? q * 90 : -1;
}
static int preMove() {
    int value = -1;
    size_t n = sizeof(value);
    return sysctlbyname("kern.opd2515.touch_pointer_first", &value, &n, nullptr, 0) == 0 ? value : -1;
}
static bool adjustPreMove(bool tablet) {
    NSString *p = file(@"resume-pointer");
    NSFileManager *fm = NSFileManager.defaultManager;
    return reconcilePointer(
        tablet, [fm fileExistsAtPath:p], preMove,
        [](int value) {
            return sysctlbyname("kern.opd2515.touch_pointer_first", nullptr, nullptr, &value,
                                sizeof(value)) == 0;
        },
        [&] { return [@"1" writeToFile:p atomically:YES encoding:NSUTF8StringEncoding error:nil]; },
        [&] { return [fm removeItemAtPath:p error:nil]; });
}
@interface ReturnButton : NSView
@property(copy) void (^resume)(void);
@end
@implementation ReturnButton {
    BOOL pressed;
    double lastDirect;
}
- (instancetype)initWithFrame:(NSRect)r {
    if ((self = [super initWithFrame:r]))
        self.allowedTouchTypes = NSTouchTypeMaskDirect;
    return self;
}
- (BOOL)acceptsFirstResponder {
    return NO;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)e {
    return YES;
}
- (BOOL)needsPanelToBecomeKey {
    return NO;
}
- (void)drawRect:(NSRect)r {
    [NSColor.clearColor setFill];
    NSRectFillUsingOperation(self.bounds, NSCompositingOperationCopy);
    tile(self.bounds, 0x7f9ab4, 24);
    tile(NSInsetRect(self.bounds, 1, 1), pressed ? 0x204779 : 0x162333, 23);
    int c = 0xb7d9ff;
    tile(NSMakeRect(15, 17, 31, 20), c, 4);
    tile(NSMakeRect(16.6, 18.6, 27.8, 16.8), 0x162333, 2);
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 2; j++)
            tile(NSMakeRect(19 + i * 5, 25 + j * 5, 3, 3), c, 1);
    tile(NSMakeRect(23, 21, 15, 2), c, 1);
    label(@"键盘", NSMakeRect(49, 0, 52, 54), 18, 0xffffff, NSFontWeightSemibold);
}
- (void)touchesBeganWithEvent:(NSEvent *)e {
    pressed = YES;
    self.needsDisplay = YES;
    lastDirect = NSProcessInfo.processInfo.systemUptime;
}
- (void)touchesEndedWithEvent:(NSEvent *)e {
    lastDirect = NSProcessInfo.processInfo.systemUptime;
    BOOL active = pressed;
    pressed = NO;
    self.needsDisplay = YES;
    if (active)
        self.resume();
}
- (void)touchesCancelledWithEvent:(NSEvent *)e {
    pressed = NO;
    self.needsDisplay = YES;
}
- (void)mouseDown:(NSEvent *)e {
    if (NSProcessInfo.processInfo.systemUptime - lastDirect > .4) {
        pressed = YES;
        self.needsDisplay = YES;
    }
}
- (void)mouseUp:(NSEvent *)e {
    BOOL active = pressed;
    pressed = NO;
    self.needsDisplay = YES;
    if (active && NSPointInRect([self convertPoint:e.locationInWindow fromView:nil], self.bounds))
        self.resume();
}
@end

@interface Agent : NSObject <NSApplicationDelegate>
- (void)stop;
- (void)tick;
- (int)restoreOnly;
@end
@implementation Agent {
    Deck *deck;
    Panel *keyboard, *pad, *recall;
    BOOL reopening;
    NSDictionary *before;
    int target, tries, gone, ready, missing, launchDelay, unlockSamples;
    Recovery recovery;
    Release releaseState;
    PowerPolicy policy;
    Pause pauseReason;
    BOOL powered, locked, shown, access;
    double nextPrimaryAttempt;
    WindowRouter *router;
    NSTimer *pulseTimer;
}
- (void)start:(NSScreen *)s {
    int m = mode();
    if (!supportedMode(m) || !connect())
        return;
    NSDictionary *st = snapshot(s, reopening ? 1 : m);
    reopening = NO;
    if (!beginSnapshot(st, saved())) {
        pauseReason = Pause::SwitchTimeout;
        disconnect();
        mark(@"Cannot create preferences journal; check before.plist");
        return;
    }
    before = st;
    target = (angle(s) == 270) ? 270 : 90;
    tries = gone = missing = 0;
    nextPrimaryAttempt = 0;
    mark([NSString stringWithFormat:@"attach mode=%d angle=%d lock=%d", m, angle(s), [st[@"lock"] intValue]]);
    kb(@"autopopup:off");
    kb(@"doubletap:off");
    kb(@"capsule:off");
    kb(@"hide");
    post(@"opdtouch.ToggleRotationLock", @"1");
    post(@"opdtouch.SetRotation", [@(target) stringValue]);
    post(@"opdtouch.SetMode", @"trackpad");
}
- (BOOL)flushRelease {
    if (!releaseState.pending)
        return YES;
    bool cleared = releaseState.flush([] { return keys(0, nullptr, 0); }, [] { return direct(0, 0); });
    disconnect();
    return cleared;
}
- (void)closeDeck {
    [router stop];
    keyboard.ignoresMouseEvents = YES;
    [keyboard orderOut:nil];
    [pad orderOut:nil];
    if (shown) {
        [deck stopFeedback];
        [deck resetInput];
        releaseState.pending = true;
        shown = NO;
    }
    if (![self flushRelease])
        mark(@"HID release pending");
    disconnect();
}
- (void)stop {
    [self closeDeck];
    if (!before)
        return;
    NSScreen *s = internal();
    if (pauseReason == Pause::Collapse) {
        // A four-finger lift may already report trackpad at snapshot time.
        // Explicit collapse always means direct touch, including after a relaunch.
        NSMutableDictionary *prefs = [before mutableCopy];
        prefs[@"mode"] = @(rollbackMode(pauseReason, [before[@"mode"] intValue]));
        before = prefs;
        [before writeToFile:saved() atomically:YES];
        if (s && NSScreen.screens.count == 2) {
            BOOL ok = makeMain(ident(s));
            mark(ok ? @"collapse: built-in primary" : @"collapse: reposition pending");
        }
    }
    recovery.begin();
    ready = 0;
    tries = 0;
    mark(@"restore requested");
}
- (void)showReturn:(NSScreen *)s {
    if (!s || locked || pauseReason == Pause::None || recovery.pending() || NSScreen.screens.count != 2)
        return;
    NSRect box = returnFrame(s.visibleFrame);
    if (!NSEqualRects(recall.frame, box))
        [recall setFrame:box display:YES];
    if (!recall.isVisible)
        [recall orderFrontRegardless];
}
- (void)resumeDeck:(BOOL)tap {
    if (!canResume(pauseReason != Pause::None, recall.isVisible, !locked && unlocked(), recovery.pending(),
                   mode(), tap))
        return;
    NSScreen *s = internal();
    if (!s || NSScreen.screens.count != 2 || CGDisplayIsInMirrorSet(ident(s)))
        return;
    if (!tap && !acceptsGesture(pauseReason))
        return;
    if (!adjustPreMove(false))
        return;
    mark(tap ? @"return button" : @"return gesture");
    [recall orderOut:nil];
    reopening = acceptsGesture(pauseReason);
    pauseReason = Pause::None;
    ready = 2;
    [self tick];
}
- (void)powerOff {
    if (powered && field(readStatus("kern.opd2515.usb_status").UTF8String, "mode") != "1")
        return;
    if (powered && otg(0)) {
        powered = NO;
        mark(@"otg restored");
    }
}
- (void)checkPower:(BOOL)live {
    NSString *u = readStatus("kern.opd2515.usb_status");
    if (!u.length)
        return;
    auto action = policy.step(u.UTF8String, !locked && unlocked(), live, powered);
    switch (action) {
    case PowerPolicy::None:
        return;
    case PowerPolicy::Restore:
        [self powerOff];
        return;
    case PowerPolicy::Forget:
        powered = NO;

        return;
    case PowerPolicy::Standby:
    case PowerPolicy::Late:
        if (otg(1)) {
            powered = YES;
            mark(@"OTG enabled at 500 mA");
        } else {
            mark(@"OTG unavailable");
        }
        return;
    }
}
- (void)tick {
    NSString *dp = readStatus("kern.opd2515.dp_status");
    std::string_view link(dp.UTF8String);
    BOOL live = field(link, "dpu") == "1" || (field(link, "hpd") == "1" && field(link, "s2") == "1");
    if (access != AXIsProcessTrusted()) {
        access = AXIsProcessTrusted();
        mark(access ? @"window access enabled" : @"window access pending");
    }
    BOOL active = unlocked();
    if (recoveredUnlock(locked, active, unlockSamples))
        [self unlock:nil];
    BOOL awake = !locked && active;
    if (autoPower && (awake || powered))
        [self checkPower:live];
    bool released = [self flushRelease];
    if (!awake) {
        [recall orderOut:nil];
        if (shown)
            [self closeDeck];
        return;
    }
    if (!released && before && !recovery.pending()) {
        pauseReason = Pause::HidFailure;
        [self stop];
    }
    if (recovery.pending()) {
        if (!running()) {
            recovery.begin();
            if ((launchDelay = (launchDelay + 1) % 20) == 1)
                startControl();
            return;
        }
        NSScreen *screen = internal();
        bool extended =
            live && screen && NSScreen.screens.count == 2 && !CGDisplayIsInMirrorSet(ident(screen));
        bool detached = disconnected(extended, gone);
        if (!extended && pauseReason != Pause::None && !detached)
            return;
        if (detached) {
            pauseReason = Pause::None;
            reopening = NO;
        }
        // A failed pointer restore may delay retiring the journal, never
        // the HID release, preference restore, or rotation unlock.
        auto pointer = recoverPointer(pauseReason, adjustPreMove);
        bool needsPrimary = extended && (pauseReason == Pause::Collapse || [before[@"main"] boolValue]);
        bool primary = !needsPrimary || CGMainDisplayID() == ident(screen);
        auto prefs = inputPrefs();
        bool prefsMatch = true;
        for (NSString *key in @[ @"auto", @"edge", @"double" ]) {
            if ([prefs[key] boolValue] != [before[key] boolValue])
                prefsMatch = false;
        }
        int expected = [before[@"angle"] intValue];
        int display = screen ? angle(screen) : -1, sensor = touchAngle(), current = mode();
        bool matched = screen && Recovery::aligned([before[@"mode"] intValue], expected, current, display,
                                                   sensor, primary);
        // Unlocking can legitimately rotate the panel to match the current grip.
        bool savedLock = [before[@"lock"] boolValue];
        bool finalMatch = pointer == PointerStatus::Ready && screen &&
                          savedLock == [prefs[@"lock"] boolValue] &&
                          Recovery::aligned([before[@"mode"] intValue], savedLock ? expected : display,
                                            current, display, sensor, primary);
        switch (recovery.poll(matched, prefsMatch, finalMatch, released)) {
        case Recovery::Request:
            if (!primary)
                makeMain(ident(screen));
            if (pauseReason == Pause::Collapse && extended) {
                CGRect b = CGDisplayBounds(ident(screen));
                CGWarpMouseCursorPosition(CGPointMake(CGRectGetMidX(b), CGRectGetMidY(b)));
            }
            restorePrefs(before);
            break;
        case Recovery::Wait:
            break;
        case Recovery::RestoreLock:
            restoreLock(before);
            break;
        case Recovery::Done:
            if (![NSFileManager.defaultManager removeItemAtPath:saved() error:nil]) {
                mark(@"Could not retire saved preferences");
                recovery.begin();
                break;
            }
            mark(@"Restored input and display");
            before = nil;
            if (pauseReason != Pause::None && extended)
                [self showReturn:screen];
            break;
        }
        return;
    }
    NSScreen *s = internal();
    BOOL attached = live && s && NSScreen.screens.count == 2 && !CGDisplayIsInMirrorSet(ident(s));
    if (!attached) {
        [router stop];
        if (live && ready == 0 && gone == 2)
            mark([NSString stringWithFormat:@"dp screens=%lu builtin=%d mirror=%d",
                                            (unsigned long)NSScreen.screens.count, s != nil,
                                            s ? CGDisplayIsInMirrorSet(ident(s)) : 0]);
        ready = 0;
        [recall orderOut:nil];
        if (disconnected(false, gone)) {
            pauseReason = Pause::None;
            reopening = NO;
            if (onConfirmedDetach(before != nil) == Detach::StopDeck)
                [self stop];
            else
                adjustPreMove(false);
        }
        return;
    }
    if (!released)
        return;
    gone = 0;
    if (pauseReason != Pause::None) {
        [self showReturn:s];
        if (acceptsGesture(pauseReason) && mode() == 4)
            [self resumeDeck:NO];
        return;
    }
    if (!running()) {
        if (shown)
            [self closeDeck];
        if ((launchDelay = (launchDelay + 1) % 20) == 1) {
            mark(@"starting controller");
            startControl();
        }
        return;
    }
    if (!before) {
        ready = std::min(2, ready + 1);
        if (ready == 2)
            [self start:s];
        return;
    }
    if (!shown)
        tries++;
    if (shown && mode() == 1) {
        pauseReason = Pause::Collapse;
        [self stop];
        return;
    }

    if (angle(s) != target || s.frame.size.width < s.frame.size.height || mode() != 4) {
        if (shown) {
            [self closeDeck];
            tries = 1;
        }
        if (tries % 4 == 0) {
            post(@"opdtouch.ToggleRotationLock", @"1");
            post(@"opdtouch.SetRotation", [@(target) stringValue]);
            post(@"opdtouch.SetMode", @"trackpad");
        }
        if (tries > 22) {
            mark(@"switch timed out");
            pauseReason = Pause::SwitchTimeout;
            [self stop];
        }
        return;
    }
    NSScreen *external = nil;
    for (NSScreen *x in NSScreen.screens)
        if (ident(x) != ident(s))
            external = x;
    if (!external)
        return;
    // WindowServer may accept a change before rotation has settled, then
    // undo it. Verify the live primary and retry without blocking the deck.
    double now = NSProcessInfo.processInfo.systemUptime;
    if (CGMainDisplayID() != ident(external) && now >= nextPrimaryAttempt && !pressed()) {
        nextPrimaryAttempt = now + 5;
        [router stop];
        if (makeMain(ident(external))) {
            mark(@"requested external primary");
            return;
        }
    }
    NSRect f = s.frame;
    auto region = surface(f);
    NSRect k = region.keyboard, p = region.pad;
    if (!shown || !NSEqualRects(keyboard.frame, k) || !NSEqualRects(pad.frame, p)) {
        if (!shown) {
            [deck startFeedback];
            CGRect b = CGDisplayBounds(ident(external));
            if (!pressed() && CGRectContainsPoint(CGDisplayBounds(ident(s)), pointer()))
                CGWarpMouseCursorPosition(CGPointMake(CGRectGetMidX(b), CGRectGetMidY(b)));
            mark(CGMainDisplayID() == ident(external) ? @"external primary verified"
                                                      : @"external primary pending");
        }
        [keyboard setFrame:k display:YES];
        [pad setFrame:p display:YES];
        keyboard.ignoresMouseEvents = NO;
        [pad orderFrontRegardless];
        [keyboard orderFrontRegardless];
        [deck setNeedsDisplay:YES];
        [pad.contentView setNeedsDisplay:YES];
        mark([NSString stringWithFormat:@"deck top-keys %.0fx%.0f keyboard=%.0f rotation=%d mode=%d",
                                        f.size.width, f.size.height, k.size.height, angle(s), mode()]);
        shown = YES;
    }
    if (!direct(region.split, target)) {
        if (++missing >= 3) {
            mark(@"HID unavailable");
            pauseReason = Pause::HidFailure;
            [self stop];
        }
        return;
    }
    missing = 0;
    [deck pulse];
    [router update:s external:external];
}
- (void)lock:(NSNotification *)note {
    unlockSamples = 0;
    locked = YES;
    [recall orderOut:nil];
    [self closeDeck];
}
- (void)unlock:(NSNotification *)note {
    unlockSamples = 0;
    locked = NO;
    tries = 0;
    policy.prepare = true;
}
- (void)applicationDidFinishLaunching:(NSNotification *)n {
    router = [WindowRouter new];
    access = AXIsProcessTrusted();
    mark(access ? @"window access enabled" : @"window access pending");
    if ([NSFileManager.defaultManager removeItemAtPath:file(@"request-window-access") error:nil] && !access) {
        NSDictionary *options = @{(__bridge NSString *)kAXTrustedCheckOptionPrompt : @YES};
        AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)options);
    }
    deck = [[Deck alloc] initWithFrame:NSMakeRect(0, 0, 1008, 400)];
    __weak Agent *weakSelf = self;
    ReturnButton *handle = [[ReturnButton alloc] initWithFrame:NSMakeRect(0, 0, 112, 54)];
    handle.resume = ^{
        dispatch_async(dispatch_get_main_queue(), ^{
            [weakSelf resumeDeck:YES];
        });
    };
    recall = panel(handle);
    recall.opaque = NO;
    recall.backgroundColor = NSColor.clearColor;
    recall.hasShadow = YES;
    adjustPreMove(false);
    deck.dismiss = ^{
        Agent *a = weakSelf;
        if (a && a->shown && !a->recovery.pending() && !a->locked) {
            a->pauseReason = Pause::Collapse;
            [a stop];
        }
    };
    keyboard = panel(deck);
    pad = panel([[Pad alloc] initWithFrame:NSMakeRect(0, 0, 1008, 272)]);
    pad.ignoresMouseEvents = YES;
    before = loadSnapshot();
    if (before) {
        releaseState.pending = true;
        recovery.begin();
    }
    powered = NO;
    NSDistributedNotificationCenter *c = NSDistributedNotificationCenter.defaultCenter;
    [c addObserver:self selector:@selector(lock:) name:@"com.apple.screenIsLocked" object:nil];
    [c addObserver:self selector:@selector(unlock:) name:@"com.apple.screenIsUnlocked" object:nil];
    mark([NSString stringWithFormat:@"ready mode=%d internal=%d active=%d controller=%d", mode(),
                                    internal() != nil, unlocked(), running()]);
    pulseTimer = [NSTimer scheduledTimerWithTimeInterval:.65
                                                 repeats:YES
                                                   block:^(NSTimer *t) {
                                                       [weakSelf tick];
                                                   }];
}
- (int)restoreOnly {
    if (!unlocked())
        return 4;
    before = loadSnapshot();
    NSFileManager *fm = NSFileManager.defaultManager;
    auto plan =
        planRestore(before != nil, [fm fileExistsAtPath:saved()],
                    [fm fileExistsAtPath:file(@"resume-pointer")], [] { return adjustPreMove(false); });
    if (plan == RestorePlan::PointerOnly)
        return 0;
    if (plan != RestorePlan::Preferences || !running())
        return 4;
    releaseState.pending = true;
    recovery.begin();
    for (int i = 0; i < 15; i++) {
        if (!unlocked() || !running())
            break;
        [self tick];
        if (!recovery.pending())
            return 0;
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.65]];
    }
    restoreLock(before);
    return 5;
}
- (void)applicationWillTerminate:(NSNotification *)n {
    [pulseTimer invalidate];
    [NSDistributedNotificationCenter.defaultCenter removeObserver:self];
    [router stop];
    if (before) {
        [self stop];
        restorePrefs(before);
        restoreLock(before);
        restorePrimary(before);
    }
    adjustPreMove(false);
    [self powerOff];
}
@end
#include "DesktopTests.inc"
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--test"))
            return selftest();
        if (getuid() < 500 || geteuid() != getuid() || !readStatus("kern.opd2515.usb_status").length)
            return 2;
        if (argc > 2)
            return 2;
        if (argc == 2 && !strcmp(argv[1], "--sources")) {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
            return reportSources();
        }
        autoPower = (argc == 2 && !strcmp(argv[1], "--auto-otg"));
        if (argc == 1)
            autoPower = [[NSUserDefaults.standardUserDefaults
                persistentDomainForName:@"local.opd2515.desktop"][@"AutomaticOTG"] boolValue];
        if (argc == 2 && !autoPower && strcmp(argv[1], "--restore") && strcmp(argv[1], "--check"))
            return 2;
        if (![NSFileManager.defaultManager createDirectoryAtPath:folder()
                                     withIntermediateDirectories:YES
                                                      attributes:@{
                                                          NSFilePosixPermissions : @0700
                                                      }
                                                           error:nil])
            return 2;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        SessionLock instance;
        if ((argc != 2 || strcmp(argv[1], "--check")) &&
            !instance.acquire(file(@"agent.lock").fileSystemRepresentation)) {
            fprintf(stderr, "Cannot lock desktop state. Stop the current agent before restoring.\n");
            return 6;
        }
        if (argc == 2 && !strcmp(argv[1], "--restore"))
            return [[Agent new] restoreOnly];
        if (argc == 2 && !strcmp(argv[1], "--check")) {
            printf("session=%d panel=%d mode=%d controller=%d hid=%d\n", unlocked(), internal() != nil,
                   mode(), running(), connect());
            bool valid = unlocked() && internal() && supportedMode(mode()) && running() && connect();
            disconnect();
            return valid ? 0 : 3;
        }
        __attribute__((objc_precise_lifetime)) Agent *agent = [Agent new];
        NSApp.delegate = agent;
        [NSApp run];
        (void)agent;
        return 0;
    }
}
