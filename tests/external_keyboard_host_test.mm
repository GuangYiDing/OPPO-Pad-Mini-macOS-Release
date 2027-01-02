// SPDX-License-Identifier: BSD-2-Clause-Patent
// Replay keyboard matches/removals without opening any HID devices.
#import <Foundation/Foundation.h>
#import <IOKit/hid/IOHIDManager.h>
#include <cassert>

static CFTypeRef keyboardProperty(IOHIDDeviceRef device, CFStringRef key) {
    return CFDictionaryGetValue((CFDictionaryRef)device, key);
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#define IOHIDDeviceGetProperty keyboardProperty
#include "../tools/tablet/OPDTouchControl/OPDHidBridge.mm"
#undef IOHIDDeviceGetProperty
#pragma clang diagnostic pop
extern "C" void opd_reload_control_center(void) {}

int main() {
    @autoreleasepool {
        OPDTouchBridge *bridge = [[OPDTouchBridge alloc] init];
        NSMutableArray *changes = [NSMutableArray array];
        bridge.onExternalKeyboardChanged = ^(BOOL online) { [changes addObject:@(online)]; };
        auto match = [&](NSDictionary *properties) {
            onExtKbdMatched((__bridge void *)bridge, 0, nullptr, (__bridge IOHIDDeviceRef)properties);
        };
        auto remove = [&](NSDictionary *properties) {
            onExtKbdRemoved((__bridge void *)bridge, 0, nullptr, (__bridge IOHIDDeviceRef)properties);
        };

        // hidutil list, OPD2515 without an external keyboard. Both advertise GD Keyboard.
        match(@{@"VendorID": @0x627, @"ProductID": @1, @"Transport": @"USB",
                @"Product": @"OPD2515 Virtual Keyboard"});
        assert(!bridge.hasExternalHardwareKeyboard);
        NSDictionary *openLogi = @{@"VendorID": @0x5ac, @"ProductID": @0x4f4c,
                                  @"Product": @"OpenLogi Virtual Keyboard", @"Transport": @"Virtual"};
        match(openLogi);
        assert(!bridge.hasExternalHardwareKeyboard);
        match(@{@"Transport": @"Virtual"});
        match(@{@"Transport": @"vIrTuAl", @"Product": @"Input Bridge"});
        match(@{@"Transport": @"USB", @"HIDVirtualDevice": @YES});
        match(@{@"HIDVirtualDevice": @1});
        match(@{@"Transport": @"SPI", @"Built-In": @YES});
        match(@{@"Transport": @"USB", @"Built-In": @1});
        match(@{@"Transport": @"USB", @"Product": @"Remapper VirtualHIDKeyboard 1.0"});
        match(@{@"Product": @"Generic Virtual Keyboard"});
        match(@{@"Product": @"OPPO Pencil 3"});
        match(@{@"VendorID": @0xd2, @"ProductID": @0x580, @"Transport": @"BluetoothLowEnergy"});
        assert(changes.count == 0);

        NSDictionary *usb = @{@"Transport": @"USB", @"VendorID": @0x5ac};
        NSDictionary *bt = @{@"Transport": @"Bluetooth"};
        match(usb);
        assert(bridge.hasExternalHardwareKeyboard);
        match(bt);
        remove(openLogi);
        remove(usb);
        assert(bridge.hasExternalHardwareKeyboard && changes.count == 1);
        match(openLogi);
        remove(bt);
        assert(!bridge.hasExternalHardwareKeyboard);
        assert(([changes isEqualToArray:@[@YES, @NO]]));
        for (NSDictionary *device in @[
            @{@"Transport": @"BluetoothLowEnergy", @"HIDVirtualDevice": @NO},
            @{@"Transport": @"Bluetooth Low Energy", @"Built-In": @0},
            @{@"Transport": @"USB", @"Product": @"Virtual Instruments", @"Built-In": @NO},
            @{@"Transport": @"USB", @"VendorID": @0x5ac, @"ProductID": @0x4f4c},
            @{@"Product": @"Keyboard"}, @{},
            @{@"Transport": @1, @"Product": @3, @"HIDVirtualDevice": @"bad", @"Built-In": @"0"},
        ]) {
            match(device);
            assert(bridge.hasExternalHardwareKeyboard);
            remove(device);
            assert(!bridge.hasExternalHardwareKeyboard);
        }
        puts("PASS: external keyboard detection and hotplug");
    }
}
