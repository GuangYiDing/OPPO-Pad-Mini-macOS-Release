// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
static int number(io_service_t s, CFStringRef name) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(s, name, kCFAllocatorDefault, 0);
    int result = -1;
    if (value && CFGetTypeID(value) == CFNumberGetTypeID())
        CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &result);
    if (value)
        CFRelease(value);
    return result;
}
static io_service_t control() {
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("Opd2515TouchHid"), &it) !=
        KERN_SUCCESS)
        return 0;
    io_service_t found = 0;
    while (io_service_t s = IOIteratorNext(it)) {
        if (number(s, CFSTR("VendorID")) == 0x27c6 && number(s, CFSTR("ProductID")) == 0x9969) {
            found = s;
            break;
        }
        IOObjectRelease(s);
    }
    IOObjectRelease(it);
    return found;
}
