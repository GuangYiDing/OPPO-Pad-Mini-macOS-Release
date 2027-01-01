// SPDX-License-Identifier: BSD-2-Clause-Patent
// Same retained-reference boundary used by OPDHidBridge, without IOKit.
#include "../tools/tablet/OPDTouchControl/OPDRetainedSlot.h"
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <thread>

struct Device { std::atomic<int> refs{1}; };
static std::mutex barrier;
static std::condition_variable changed;
static bool pauseRetain = false, entered = false, resumeRetain = false;
static std::atomic<bool> retainedDead{false};
static void retain(Device *device) {
    std::unique_lock<std::mutex> lock(barrier);
    if (pauseRetain) {
        entered = true; changed.notify_all();
        changed.wait(lock, [] { return resumeRetain; });
    }
    if (device->refs.fetch_add(1) <= 0) retainedDead = true;
}
static void release(Device *device) { assert(device->refs.fetch_sub(1) > 0); }

int main() {
    Device device;
    OPDRetainedSlot<Device *, retain, release> slot;
    slot.reset(&device);
    release(&device); // only the slot owns it now, like a removed HID match
    pauseRetain = true;
    Device *copy = nullptr;
    std::thread reader([&] { copy = slot.copy(); });
    {
        std::unique_lock<std::mutex> lock(barrier);
        changed.wait(lock, [] { return entered; });
    }
    auto removed = std::async(std::launch::async, [&] { slot.reset(); });
    bool blocked = removed.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout;
    {
        std::lock_guard<std::mutex> lock(barrier);
        resumeRetain = true; changed.notify_all();
    }
    reader.join(); removed.get();
    assert(blocked && "removal must wait until lookup has retained the device");
    assert(!retainedDead && copy == &device && device.refs == 1);
    release(copy);
    assert(device.refs == 0 && slot.copy() == nullptr);
    std::puts("PASS: hid_device_slot_host_test (lookup/retain vs removal, retained lifetime, empty slot)");
}
