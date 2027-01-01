// SPDX-License-Identifier: BSD-2-Clause
// OPD2515: let macOS Accessibility Keyboard receive absolute clicks at
// LoginWindow. Restore direct touch when the Aqua user's session starts.
// No input callbacks, keyboard reports, files or network access.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <cstdio>
#include "Opd2515TouchGesture.h"
using namespace opd2515_touch;
#include "TouchControl.h"
static int apply(io_service_t s, int desired) {
    int previous = number(s, CFSTR("Opd2515TouchMode"));
    if (previous < 1 || previous > 4)
        return 3;
    if (previous == desired || (desired == kModeTouch && previous != kModeMouse)) {
        printf("OPD2515 unchanged=%d\n", previous);
        return 0;
    }
    auto device = IOHIDDeviceCreate(kCFAllocatorDefault, s);
    if (!device)
        return 4;
    auto rc = IOHIDDeviceOpen(device, kIOHIDOptionsTypeNone);
    if (rc == kIOReturnSuccess) {
        uint8_t report[kTouchCtrlReportLen] = {};
        GestureConfig config = {};
        encodeTouchControlReport(desired, 0, config, kCtrlApplyMode, report);
        TouchControlDecoded decoded = {};
        if (!decodeTouchControlReport(report, config, decoded) || decoded.applyMask != kCtrlApplyMode ||
            decoded.mode != desired) {
            IOHIDDeviceClose(device, kIOHIDOptionsTypeNone);
            CFRelease(device);
            return 5;
        }
        rc =
            IOHIDDeviceSetReport(device, kIOHIDReportTypeFeature, kTouchCtrlReportId, report, sizeof(report));
        if (rc != kIOReturnSuccess)
            rc = IOHIDDeviceSetReport(device, kIOHIDReportTypeFeature, kTouchCtrlReportId, report + 1,
                                      sizeof(report) - 1);
        IOHIDDeviceClose(device, kIOHIDOptionsTypeNone);
    }
    CFRelease(device);
    for (int j = 0; j < 20 && rc == kIOReturnSuccess; j++) {
        usleep(50000);
        if (number(s, CFSTR("Opd2515TouchMode")) == desired) {
            printf("OPD2515 verified %d -> %d\n", previous, desired);
            return 0;
        }
    }
    printf("OPD2515 mode error %x\n", rc);
    return 6;
}
int main() {
    size_t n = 0;
    if (sysctlbyname("kern.opd2515.boot_guard", nullptr, &n, nullptr, 0) != 0)
        return 2;
    const int desired = geteuid() < 500 ? kModeMouse : kModeTouch;
    for (int i = 0; i < 36; i++) {
        if (auto s = control()) {
            int rc = apply(s, desired);
            IOObjectRelease(s);
            if (rc == 0)
                return 0;
            if (i >= 8)
                return rc;
        }
        usleep(400000);
    }
    puts("OPD2515 controller unavailable");
    return 7;
}
