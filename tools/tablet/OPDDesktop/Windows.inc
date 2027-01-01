// SPDX-License-Identifier: BSD-2-Clause
// AX and Quartz share a top-left coordinate system, unlike AppKit.
// Do not read window titles, document contents or keyboard events.
#include <atomic>
namespace desktop_windows {
struct Screens {
    CGDirectDisplayID panel, monitor;
    CGRect inside, outside, usable;
    bool valid() const {
        return panel && monitor && panel != monitor && CGDisplayIsActive(panel) &&
               CGDisplayIsActive(monitor) && !CGDisplayIsInMirrorSet(monitor) &&
               CGRectEqualToRect(inside, CGDisplayBounds(panel)) &&
               CGRectEqualToRect(outside, CGDisplayBounds(monitor));
    }
};
static CGRect workspace(CGRect bounds, CGRect frame, CGRect visible) {
    return CGRectMake(bounds.origin.x + CGRectGetMinX(visible) - CGRectGetMinX(frame),
                      bounds.origin.y + CGRectGetMaxY(frame) - CGRectGetMaxY(visible), visible.size.width,
                      visible.size.height);
}
static bool covered(CGRect r, CGRect panel) {
    return r.size.width >= 48 && r.size.height >= 24 &&
           (CGRectContainsPoint(panel, CGPointMake(CGRectGetMidX(r), CGRectGetMidY(r))) ||
            CGRectContainsPoint(panel, CGPointMake(CGRectGetMidX(r), CGRectGetMinY(r) + 12)));
}
static CGPoint limit(CGPoint p, CGSize size, CGRect work) {
    // Do not resize a window just to move it. Keep the title bar reachable.
    return CGPointMake(
        std::clamp(p.x, CGRectGetMinX(work), std::max(CGRectGetMinX(work), CGRectGetMaxX(work) - size.width)),
        std::clamp(p.y, CGRectGetMinY(work),
                   std::max(CGRectGetMinY(work), CGRectGetMaxY(work) - size.height)));
}
static CGPoint destination(CGRect r, const Screens &s) {
    double fx = (CGRectGetMidX(r) - s.inside.origin.x) / s.inside.size.width;
    double fy = (CGRectGetMidY(r) - s.inside.origin.y) / s.inside.size.height;
    return limit({s.usable.origin.x + s.usable.size.width * fx - r.size.width * .5,
                  s.usable.origin.y + s.usable.size.height * fy - r.size.height * .5},
                 r.size, s.usable);
}
static bool sameFrame(CGRect a, CGRect b) {
    return fabs(a.origin.x - b.origin.x) <= 2 && fabs(a.origin.y - b.origin.y) <= 2 &&
           fabs(a.size.width - b.size.width) <= 2 && fabs(a.size.height - b.size.height) <= 2;
}
static bool uniqueMatch(CGRect r, NSArray<NSValue *> *visible, NSArray<NSValue *> *candidates) {
    // A single on-screen frame cannot identify two windows on different Spaces.
    NSValue *matched = nil;
    for (NSValue *item in visible) {
        if (!sameFrame(item.rectValue, r))
            continue;
        if (matched)
            return false;
        matched = item;
    }
    if (!matched)
        return false;
    int count = 0;
    for (NSValue *item in candidates)
        if (sameFrame(item.rectValue, matched.rectValue) && ++count > 1)
            return false;
    return count == 1;
}
static bool titleHit(CGRect r, CGPoint p, NSString *role) {
    if (![role isEqual:@"AXWindow"] && ![role isEqual:@"AXGroup"] && ![role isEqual:@"AXStaticText"] &&
        ![role isEqual:@"AXToolbar"])
        return false;
    return CGRectContainsPoint(r, p) && p.y - r.origin.y < 32 && p.x - r.origin.x >= 80 &&
           CGRectGetMaxX(r) - p.x >= 12;
}
enum class Drag { Wait, Native, Assist };
static Drag dragAction(CGRect start, CGRect current, CGPoint first, CGPoint now, double elapsed) {
    if (!CGRectEqualToRect(current, start))
        return Drag::Native;
    if (elapsed < .09 || hypot(now.x - first.x, now.y - first.y) < 6)
        return Drag::Wait;
    return Drag::Assist;
}
static bool pressed() {
    return CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft);
}
static CGPoint pointer() {
    CGEventRef e = CGEventCreate(nullptr);
    if (!e)
        return {NAN, NAN};
    CGPoint p = CGEventGetLocation(e);
    CFRelease(e);
    return p;
}
static id attribute(id element, CFStringRef key) {
    if (!element)
        return nil;
    CFTypeRef value = nullptr;
    if (AXUIElementCopyAttributeValue((__bridge AXUIElementRef)element, key, &value) != kAXErrorSuccess)
        return nil;
    return CFBridgingRelease(value);
}
static bool value(id obj, AXValueType type, void *out) {
    if (!obj || CFGetTypeID((__bridge CFTypeRef)obj) != AXValueGetTypeID())
        return false;
    AXValueRef v = (__bridge AXValueRef)obj;
    return AXValueGetType(v) == type && AXValueGetValue(v, type, out);
}
static bool frame(id w, CGRect &out) {
    return value(attribute(w, kAXPositionAttribute), kAXValueTypeCGPoint, &out.origin) &&
           value(attribute(w, kAXSizeAttribute), kAXValueTypeCGSize, &out.size) && isfinite(out.origin.x) &&
           isfinite(out.origin.y) && isfinite(out.size.width) && isfinite(out.size.height) &&
           !CGRectIsEmpty(out);
}
static bool movable(id w) {
    if (!w || CFGetTypeID((__bridge CFTypeRef)w) != AXUIElementGetTypeID())
        return false;
    AXUIElementRef a = (__bridge AXUIElementRef)w;
    AXUIElementSetMessagingTimeout(a, .045f);
    Boolean settable = false;
    id role = attribute(w, kAXSubroleAttribute);
    return ([role isEqual:@"AXStandardWindow"] || [role isEqual:@"AXDialog"]) &&
           ![attribute(w, kAXMinimizedAttribute) boolValue] &&
           ![attribute(w, CFSTR("AXFullScreen")) boolValue] &&
           AXUIElementIsAttributeSettable(a, kAXPositionAttribute, &settable) == kAXErrorSuccess && settable;
}
static bool move(id w, CGPoint p) {
    if (!isfinite(p.x) || !isfinite(p.y))
        return false;
    AXValueRef position = AXValueCreate(kAXValueTypeCGPoint, &p);
    if (!position)
        return false;
    AXError result = AXUIElementSetAttributeValue((__bridge AXUIElementRef)w, kAXPositionAttribute, position);
    CFRelease(position);
    return result == kAXErrorSuccess;
}
// WPS zooms on the second press, before motion is available. Keep the first
// click native, then offer a small, short-lived drag target at that point.
static CGRect wpsTarget(CGRect win, CGPoint point, NSString *role) {
    CGRect strip = CGRectMake(win.origin.x + 84, win.origin.y, win.size.width - 140, 36);
    if (win.size.width < 300 || win.size.height < 120 || !CGRectContainsPoint(strip, point) ||
        !([role isEqual:@"AXWindow"] || [role isEqual:@"AXGroup"] || [role isEqual:@"AXToolbar"] ||
          [role isEqual:@"AXUnknown"] || [role isEqual:@"AXSplitGroup"]))
        return CGRectZero;
    return CGRectIntersection(strip, CGRectMake(point.x - 13, point.y - 11, 26, 22));
}
static pid_t foregroundWPS() {
    NSRunningApplication *app = NSWorkspace.sharedWorkspace.frontmostApplication;
    return [app.bundleIdentifier isEqual:@"com.kingsoft.wpsoffice.mac"] ? app.processIdentifier : 0;
}
static CGPoint dragged(CGRect window, CGPoint start, CGPoint now, CGRect work) {
    return limit({window.origin.x + now.x - start.x, window.origin.y + now.y - start.y}, window.size, work);
}
static bool modified(NSEvent *e) {
    return e.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl |
                              NSEventModifierFlagOption | NSEventModifierFlagShift);
}
} // namespace desktop_windows
using namespace desktop_windows;

@interface OPDWpsDragTarget : NSView
- (void)clear;
- (void)check;
- (void)offer:(id)window
        owner:(pid_t)pid
         rect:(CGRect)rect
         area:(CGRect)area
      screens:(Screens)pair
     deadline:(double)until;
@end

@implementation OPDWpsDragTarget {
    id target;
    pid_t owner;
    CGRect initial;
    CGPoint down;
    Screens displays;
    double deadline;
    BOOL holding;
    NSUInteger revision;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    return YES;
}
- (BOOL)needsPanelToBecomeKey {
    return NO;
}
- (void)drawRect:(NSRect)dirty {
    [[NSColor.systemBlueColor colorWithAlphaComponent:holding ? .30 : .16] setFill];
    [[NSBezierPath bezierPathWithRoundedRect:self.bounds xRadius:5 yRadius:5] fill];
}
- (void)clear {
    ++revision;
    holding = NO;
    target = nil;
    [self.window orderOut:nil];
}
- (BOOL)valid {
    return target && owner == foregroundWPS() && displays.valid() && unlocked() && AXIsProcessTrusted();
}
- (void)check {
    if (target && (![self valid] || (holding && !pressed())))
        [self clear];
}
- (void)offer:(id)window
        owner:(pid_t)pid
         rect:(CGRect)rect
         area:(CGRect)area
      screens:(Screens)pair
     deadline:(double)until {
    double left = until - NSProcessInfo.processInfo.systemUptime;
    if (left <= 0 || !CGRectContainsPoint(area, pointer()) || pid != foregroundWPS() || !pair.valid() ||
        !unlocked())
        return;
    target = window;
    owner = pid;
    initial = rect;
    displays = pair;
    deadline = until;
    NSUInteger ticket = ++revision;
    area.origin.y = CGDisplayBounds(CGMainDisplayID()).size.height - CGRectGetMaxY(area);
    [self.window setFrame:area display:YES];
    [self.window orderFrontRegardless];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(left * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
                       if (self->revision == ticket && !self->holding)
                           [self clear];
                   });
}
- (void)mouseDown:(NSEvent *)event {
    CGRect actual;
    if (modified(event) || event.timestamp > deadline || ![self valid] ||
        !desktop_windows::frame(target, actual) || !CGRectEqualToRect(initial, actual)) {
        [self clear];
        return;
    }
    down = pointer();
    holding = YES;
    [self setNeedsDisplay:YES];
}
- (void)mouseDragged:(NSEvent *)event {
    if (!holding)
        return;
    CGPoint now = pointer();
    if (![self valid] || !CGRectContainsPoint(displays.outside, now) ||
        !desktop_windows::move(target, dragged(initial, down, now, displays.usable)))
        [self clear];
}
- (void)mouseUp:(NSEvent *)event {
    [self clear];
}
@end

@interface WindowRouter : NSObject
- (void)update:(NSScreen *)panel external:(NSScreen *)monitor;
- (void)stop;
@end

@implementation WindowRouter {
    dispatch_queue_t queue;
    id monitorToken;
    OPDWpsDragTarget *spot;
    Panel *catcher;
    unsigned offerID;
    Screens screens;
    std::atomic_uint generation, contact;
    std::atomic_bool busy;
    BOOL active;
    double lastPress;
    CGPoint lastPoint;
}
- (instancetype)init {
    if ((self = [super init])) {
        queue = dispatch_queue_create("local.opd2515.desktop.windows", DISPATCH_QUEUE_SERIAL);
        spot = [[OPDWpsDragTarget alloc] initWithFrame:NSMakeRect(0, 0, 26, 22)];
        catcher = panel(spot);
        catcher.opaque = NO;
        catcher.backgroundColor = NSColor.clearColor;
        generation = 0;
        contact = 0;
        busy = false;
    }
    return self;
}
- (void)stop {
    if (monitorToken)
        [NSEvent removeMonitor:monitorToken];
    monitorToken = nil;
    [spot clear];
    ++offerID;
    active = NO;
    lastPress = 0;
    ++generation;
    ++contact;
}
// No movement monitor or event tap. Observe only the two button edges and
// sample the pointer for the lifetime of a real, held second click.
- (void)button:(NSEvent *)event {
    unsigned token = ++contact;
    if (!active || event.type != NSEventTypeLeftMouseDown || !event.CGEvent)
        return;
    CGPoint origin = CGEventGetLocation(event.CGEvent);
    bool second = event.clickCount == 2 || (event.clickCount == 1 && lastPress > 0 &&
                                            event.timestamp - lastPress <= NSEvent.doubleClickInterval &&
                                            hypot(origin.x - lastPoint.x, origin.y - lastPoint.y) < 6);
    lastPress = event.timestamp;
    lastPoint = origin;
    Screens pair = screens;
    unsigned ticket = ++offerID;
    [spot clear];
    pid_t pid = foregroundWPS();
    if (pid && !second && !modified(event) && CGRectContainsPoint(pair.outside, origin)) {
        double until = event.timestamp + NSEvent.doubleClickInterval;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
            AXUIElementRef root = AXUIElementCreateApplication(pid), found = nullptr;
            AXUIElementSetMessagingTimeout(root, .04f);
            AXUIElementCopyElementAtPosition(root, origin.x, origin.y, &found);
            id hit = CFBridgingRelease(found);
            if (hit)
                AXUIElementSetMessagingTimeout((__bridge AXUIElementRef)hit, .04f);
            NSString *role = attribute(hit, kAXRoleAttribute);
            id window = [role isEqual:@"AXWindow"] ? hit : attribute(hit, kAXWindowAttribute);
            if (!window)
                window = attribute((__bridge id)root, kAXFocusedWindowAttribute);
            CFRelease(root);
            CGRect rect;
            if (!window || CFGetTypeID((__bridge CFTypeRef)window) != AXUIElementGetTypeID())
                return;
            AXUIElementSetMessagingTimeout((__bridge AXUIElementRef)window, .04f);
            if (!frame(window, rect))
                return;
            CGRect area = wpsTarget(rect, origin, role ?: @"AXUnknown");
            if (CGRectIsEmpty(area) || [attribute(window, CFSTR("AXFullScreen")) boolValue] ||
                [attribute(window, kAXMinimizedAttribute) boolValue])
                return;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (self->active && ticket == self->offerID)
                    [self->spot offer:window owner:pid rect:rect area:area screens:pair deadline:until];
            });
        });
        return;
    }
    if (!second || !CGRectContainsPoint(pair.outside, origin) ||
        (event.modifierFlags &
         (NSEventModifierFlagCommand | NSEventModifierFlagControl | NSEventModifierFlagOption)))
        return;
    double began = NSProcessInfo.processInfo.systemUptime;
    dispatch_async(queue, ^{
        if (self->contact != token || !pressed())
            return;
        AXUIElementRef system = AXUIElementCreateSystemWide(), item = nullptr;
        AXUIElementSetMessagingTimeout(system, .06f);
        AXUIElementCopyElementAtPosition(system, origin.x, origin.y, &item);
        CFRelease(system);
        if (!item)
            return;
        id hit = CFBridgingRelease(item);
        AXUIElementSetMessagingTimeout((__bridge AXUIElementRef)hit, .045f);
        NSString *role = attribute(hit, kAXRoleAttribute);
        id window = [role isEqual:@"AXWindow"] ? hit : attribute(hit, kAXWindowAttribute);
        CGRect initial;
        if (!movable(window) || !frame(window, initial) || !titleHit(initial, origin, role))
            return;
        bool assisting = false;
        double movedAt = -1;
        CGPoint last = initial.origin;
        while (self->contact == token && pressed()) {
            @autoreleasepool {
                double age = NSProcessInfo.processInfo.systemUptime - began;
                if (age > 30 || !pair.valid() || !unlocked())
                    break;
                CGPoint cursor = pointer();
                if (!CGRectContainsPoint(pair.outside, cursor))
                    break;
                if (!assisting) {
                    CGRect actual;
                    if (!frame(window, actual))
                        break;
                    auto decision = dragAction(initial, actual, origin, cursor, age);
                    if (decision == Drag::Native)
                        break;
                    // A long second press may precede any motion. Give AppKit
                    // time to begin a native drag after motion actually starts.
                    if (decision == Drag::Assist) {
                        if (movedAt < 0)
                            movedAt = age;
                        assisting = age - movedAt >= .05;
                    } else {
                        movedAt = -1;
                    }
                }
                if (assisting) {
                    CGPoint p = dragged(initial, origin, cursor, pair.usable);
                    if (!CGPointEqualToPoint(last, p)) {
                        if (self->contact != token || !pressed() || !move(window, p))
                            break;
                        last = p;
                    }
                }
            }
            usleep(16000);
        }
    });
}
- (void)update:(NSScreen *)panel external:(NSScreen *)monitor {
    if (!monitor || !AXIsProcessTrusted()) {
        if (active)
            [self stop];
        return;
    }
    auto builtIn = ident(panel), ext = ident(monitor);
    CGRect bounds = CGDisplayBounds(ext);
    Screens pair = {builtIn, ext, CGDisplayBounds(builtIn), bounds,
                    workspace(bounds, monitor.frame, monitor.visibleFrame)};
    if (!pair.valid() || CGRectIsEmpty(pair.usable) || CGRectIsEmpty(pair.inside)) {
        [self stop];
        return;
    }
    if (active && (ext != screens.monitor || builtIn != screens.panel ||
                   !CGRectEqualToRect(pair.inside, screens.inside) ||
                   !CGRectEqualToRect(pair.outside, screens.outside)))
        [self stop];
    screens = pair;
    if (!active) {
        active = YES;
        __weak WindowRouter *weakSelf = self;
        monitorToken =
            [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp
                                                   handler:^(NSEvent *e) {
                                                       [weakSelf button:e];
                                                   }];
    }
    [spot check];
    if (pressed() || busy.exchange(true))
        return;
    unsigned epoch = generation;
    dispatch_async(queue, ^{
        [self relocate:pair epoch:epoch];
        self->busy = false;
    });
}
- (void)relocate:(Screens)pair epoch:(unsigned)epoch {
    if (generation != epoch || pressed() || !pair.valid())
        return;
    // Select only owners of visible, normal-layer windows covering the panel.
    NSArray *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
    NSMutableDictionary<NSNumber *, NSMutableArray *> *owners = [NSMutableDictionary dictionary];
    for (NSDictionary *info in windows) {
        CGRect rect;
        if (!info[(__bridge NSString *)kCGWindowBounds] ||
            [info[(__bridge NSString *)kCGWindowLayer] intValue] != 0 ||
            !CGRectMakeWithDictionaryRepresentation(
                (__bridge CFDictionaryRef)info[(__bridge NSString *)kCGWindowBounds], &rect) ||
            !covered(rect, pair.inside))
            continue;
        NSNumber *pid = info[(__bridge NSString *)kCGWindowOwnerPID];
        if (pid.intValue > 1 && pid.intValue != getpid()) {
            if (!owners[pid])
                owners[pid] = [NSMutableArray array];
            [owners[pid] addObject:[NSValue valueWithRect:rect]];
        }
    }
    for (NSNumber *pid in owners) {
        if (generation != epoch || pressed())
            return;
        AXUIElementRef app = AXUIElementCreateApplication(pid.intValue);
        AXUIElementSetMessagingTimeout(app, .06f);
        NSArray *list = attribute((__bridge id)app, kAXWindowsAttribute);
        CFRelease(app);
        if (![list isKindOfClass:NSArray.class])
            continue;
        // Snapshot all AX frames before moving any window. Minimized and
        // immovable peers can also make a geometry match ambiguous.
        NSMutableArray<NSValue *> *frames = [NSMutableArray array];
        for (id window in list) {
            if (generation != epoch || pressed())
                return;
            CGRect r;
            if (CFGetTypeID((__bridge CFTypeRef)window) != AXUIElementGetTypeID())
                break;
            AXUIElementSetMessagingTimeout((__bridge AXUIElementRef)window, .045f);
            if (!frame(window, r))
                break;
            [frames addObject:[NSValue valueWithRect:r]];
        }
        if (frames.count != list.count)
            continue;
        for (NSUInteger i = 0; i < list.count; ++i) {
            if (generation != epoch || pressed())
                return;
            id window = list[i];
            CGRect r = frames[i].rectValue, current;
            if (!covered(r, pair.inside) || !uniqueMatch(r, owners[pid], frames) ||
                !movable(window) || !frame(window, current) || !CGRectEqualToRect(current, r))
                continue;
            CGPoint target = destination(r, pair);
            if (CGPointEqualToPoint(r.origin, target))
                continue;
            if (generation != epoch || pressed() || !pair.valid() || !unlocked())
                return;
            move(window, target);
        }
    }
}
@end
