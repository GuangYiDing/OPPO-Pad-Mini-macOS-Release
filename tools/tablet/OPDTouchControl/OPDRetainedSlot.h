// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <mutex>
#include <utility>

// Own one retained device reference. The lookup and retain must be atomic
// against replacement/removal; IO alone being serial does not protect lookup.
template <typename T, void (*Retain)(T), void (*Release)(T)>
class OPDRetainedSlot {
    std::mutex mutex_;
    T value_ = nullptr;
public:
    OPDRetainedSlot() = default;
    OPDRetainedSlot(const OPDRetainedSlot &) = delete;
    OPDRetainedSlot &operator=(const OPDRetainedSlot &) = delete;
    ~OPDRetainedSlot() { reset(); }
    void reset(T next = nullptr) {
        if (next) Retain(next);
        T previous;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            previous = std::exchange(value_, next);
        }
        if (previous) Release(previous);
    }
    T copy() {
        std::lock_guard<std::mutex> guard(mutex_);
        T result = value_;
        if (result) Retain(result);
        return result;
    }
};
