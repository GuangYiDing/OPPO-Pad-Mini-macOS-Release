// SPDX-License-Identifier: BSD-2-Clause-Patent

#include <cassert>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "../tools/tablet/OPDTouchControl/OPDHidBridge.mm"
#pragma clang diagnostic pop

// No Control Center process or trackpad preferences are needed to exercise
// the app's gesture dispatch and defaults.
extern "C" void opd_reload_control_center(void) {}

static NSString *panelSuiteName() {
    static NSString *const name = NSUUID.UUID.UUIDString;
    return name;
}

@interface OPDTestTouchBridge : OPDTouchBridge
@end

@implementation OPDTestTouchBridge
- (void)commitConfigChange {}

- (NSUserDefaults *)panelDefaults {
    // Share one suite across bridge instances, with a new domain for every test process.
    static NSUserDefaults *defaults = [[NSUserDefaults alloc] initWithSuiteName:panelSuiteName()];
    return defaults;
}
@end

static opd2515_touch::GestureOutput topRightEdgeSwipe() {
    using namespace opd2515_touch;
    TouchGestureEngine gesture;
    initGestureEngine(gesture);
    int32_t maxX, maxY, px, py;
    int32_t contact = 0;
    logicalBoundsForRotation(0, maxX, maxY);
    logicalToPhysPx(maxX - 100, 12, 0, px, py);
    processGestureFrame(gesture, kModeTouch, 1, &px, &py, &contact, 100u);
    logicalToPhysPx(maxX - 100, 160, 0, px, py);
    return processGestureFrame(gesture, kModeTouch, 1, &px, &py, &contact, 160u);
}

int main() {
    @autoreleasepool {
        OPDTestTouchBridge *bridge = [OPDTestTouchBridge new];
        NSUserDefaults *defaults = [bridge panelDefaults];
        assert([[OPDTestTouchBridge new] panelDefaults] == defaults);
        assert([defaults objectForKey:@"TopRightSwipePanelEnabled"] == nil);

        __block unsigned panelRequests = 0;
        __block unsigned keyboardRequests = 0;
        __block unsigned stateChanges = 0;
        bridge.onTogglePanelRequested = ^{ ++panelRequests; };
        bridge.onToggleKeyboardRequested = ^{ ++keyboardRequests; };
        bridge.onStateChanged = ^{ ++stateChanges; };

        assert(!bridge.topRightSwipePanelEnabled);
        [bridge dispatchKernelGestureAction:topRightEdgeSwipe().keyAction];
        assert(panelRequests == 0);

        [bridge setTopRightSwipePanelEnabledValue:YES];
        assert(stateChanges == 1);
        assert(bridge.topRightSwipePanelEnabled);
        const auto enabledSwipe = topRightEdgeSwipe();
        assert(enabledSwipe.keyAction == opd2515_touch::kGestKeyControlCenter);
        assert(enabledSwipe.suppressDirectTouch && enabledSwipe.cancelDirectTouch);
        [bridge dispatchKernelGestureAction:enabledSwipe.keyAction];
        assert(panelRequests == 1);

        [bridge setTopRightSwipePanelEnabledValue:NO];
        assert(stateChanges == 2);
        assert([[defaults objectForKey:@"TopRightSwipePanelEnabled"] isEqual:@NO]);
        assert(![OPDTestTouchBridge new].topRightSwipePanelEnabled);
        // The system gesture still owns the edge swipe when the panel shortcut is off.
        const auto disabledSwipe = topRightEdgeSwipe();
        assert(disabledSwipe.keyAction == opd2515_touch::kGestKeyControlCenter);
        assert(disabledSwipe.suppressDirectTouch && disabledSwipe.cancelDirectTouch);
        [bridge dispatchKernelGestureAction:disabledSwipe.keyAction];
        assert(panelRequests == 1);
        [bridge onExternalTogglePanel:nil];
        assert(panelRequests == 2);
        [bridge dispatchKernelGestureAction:opd2515_touch::kGestKeyToggleKeyboard];
        assert(keyboardRequests == 1);

        [bridge setTopRightSwipePanelEnabledValue:YES];
        assert([OPDTestTouchBridge new].topRightSwipePanelEnabled);
        [bridge dispatchKernelGestureAction:opd2515_touch::kGestKeyControlCenter];
        assert(panelRequests == 3);

        [bridge resetDefaults];
        assert(!bridge.topRightSwipePanelEnabled);
        assert([defaults objectForKey:@"TopRightSwipePanelEnabled"] == nil);
        [bridge dispatchKernelGestureAction:topRightEdgeSwipe().keyAction];
        assert(panelRequests == 3);

        [defaults removePersistentDomainForName:panelSuiteName()];
    }
}
