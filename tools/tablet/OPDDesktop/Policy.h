// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <charconv>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdint>
#include <string_view>

namespace opd_desktop {

// Parse only complete, unambiguous key=value tokens emitted by Opd2515Usb.
inline std::string_view field(std::string_view status, std::string_view key) {
    std::string_view result;
    bool seen = false;
    while (!status.empty()) {
        auto end = status.find_first_of(" \t\n");
        auto item = status.substr(0, end);
        if (item.size() > key.size() && item[key.size()] == '=' && item.substr(0, key.size()) == key) {
            if (seen)
                return {};
            result = item.substr(key.size() + 1);
            seen = true;
        }
        if (end == status.npos)
            break;
        status.remove_prefix(end + 1);
    }
    return result;
}

// The agent and the manual restore command share one preferences journal.
class SessionLock {
    int fd = -1;

  public:
    SessionLock() = default;
    SessionLock(const SessionLock &) = delete;
    SessionLock &operator=(const SessionLock &) = delete;
    ~SessionLock() {
        if (fd >= 0)
            close(fd);
    }
    bool acquire(const char *path) {
        if (fd >= 0)
            return false;
        fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        struct stat st{};
        if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() && st.st_nlink == 1 &&
            !flock(fd, LOCK_EX | LOCK_NB))
            return true;
        if (fd >= 0)
            close(fd);
        fd = -1;
        return false;
    }
};

struct PowerPolicy {
    bool prepare = true;
    bool attempted = false;
    bool wasEmpty = false;
    bool hadPeripheral = false;
    bool returning = false;
    enum Action { None, Standby, Late, Restore, Forget };

    Action step(std::string_view status, bool awake, bool live, bool owned) {
        auto mode = field(status, "mode");
        if (mode != "0" && mode != "1" && mode != "2")
            return None;
        auto partner = field(status, "partner");
        auto con = field(status, "con");
        bool empty = partner == "NONE" && con == "0";
        bool pc = partner == "DFP" && con == "1";
        bool peripheral = partner == "CABLE+UFP" || partner == "UFP";
        if (empty && !wasEmpty) {
            attempted = false;
            prepare = true;
        }
        wasEmpty = empty;
        if (peripheral)
            hadPeripheral = true;
        if (!owned && mode != "0") {
            // Leave manually selected and pre-login OTG modes alone.
            prepare = false;
            attempted = peripheral;
        }
        if (owned && mode != "1") {
            // The user or the driver's idle timer turned it off.
            prepare = false;
            attempted = peripheral;
            return Forget;
        }
        if (pc && hadPeripheral && !live) {
            if (!returning) {
                returning = true;
                return None;
            }
            if (owned)
                return Restore; // Clear ownership only after the writer reports success.
            prepare = attempted = hadPeripheral = returning = false;
            return None;
        }
        returning = false;
        if (!awake || live || owned || mode != "0" || field(status, "host") != "0" ||
            field(status, "vbus_ma") != "500" || field(status, "idle_s") != "600")
            return None;
        if (prepare && (pc || empty)) {
            prepare = false;
            return Standby;
        }
        if (attempted || partner != "CABLE+UFP" || con != "0" || field(status, "vbus") != "0")
            return None;
        auto mv = field(status, "vbus_mv");
        if (mv.empty())
            return None;
        unsigned value = 0;
        auto parsed = std::from_chars(mv.data(), mv.data() + mv.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != mv.data() + mv.size() || value >= 800)
            return None;
        prepare = false;
        attempted = true;
        return Late;
    }
};

// Local actions must never enter the six HID slots.
constexpr int kLanguageKey = 300, kHideKey = 301;
enum { kPinyin = 1, kABC = 2 };
inline int sourceForID(std::string_view id) {
    if (id == "com.apple.inputmethod.SCIM.ITABC")
        return kPinyin;
    if (id == "com.apple.keylayout.ABC")
        return kABC;
    return 0;
}

// Only an observed source can light a key. A selection request may be
// ignored (e.g. a password field), delayed or superseded by another app.
struct SourceState {
    int current = 0, requested = 0, superseded = 0;
    double deadline = 0, warningUntil = 0;
    int next() const { return (requested ? requested : current) == kPinyin ? kABC : kPinyin; }
    void request(int key, double now) {
        if (requested && requested != key)
            superseded = requested;
        requested = key;
        deadline = now + .65;
        warningUntil = 0;
    }
    // One bounded correction if the previous selection takes effect after a
    // reverse tap. Outside that window a menu or app change always wins.
    int observe(int key, double now) {
        if (current != key)
            warningUntil = 0;
        current = key;
        if (superseded && now < deadline) {
            if (current != superseded)
                return 0;
            superseded = 0;
            deadline = now + .65;
            return requested;
        }
        superseded = 0;
        if (requested && (current == requested || now >= deadline)) {
            if (current != requested)
                warningUntil = now + 2;
            requested = 0;
        }
        return 0;
    }
};

struct KeyReport {
    uint8_t codes[6]{};
    int count = 0;
    int mods = 0;

    bool modifierOverlapsKey(int usage) const { return count > 0 && usage >= 224 && usage <= 231; }

    bool add(int usage) {
        if (usage >= 224 && usage <= 231) {
            mods |= 1 << (usage - 224);
            return true;
        }
        if (usage < 1 || usage >= 224 || count == 6)
            return false;
        for (int i = 0; i < count; ++i)
            if (codes[i] == usage)
                return false;
        codes[count++] = static_cast<uint8_t>(usage);
        return true;
    }
};

inline bool supportedMode(int mode) { return mode == 1 || mode == 4; }

// Remain in recovery until both the display and the HID driver agree on
// the saved orientation. No timeout is evidence of a new trackpad gesture.
struct Recovery {
    enum Action { Request, Wait, RestoreLock, Done };
    int polls = 0;
    bool waitingForLock = false;
    bool pending() const { return polls != 0; }
    void begin() {
        polls = 1;
        waitingForLock = false;
    }
    Action poll(bool alignedNow, bool prefsMatch, bool finalMatch, bool released = true) {
        if (!pending())
            return Wait;
        if (polls == 1) {
            polls = 2;
            return Request;
        }
        if (waitingForLock && prefsMatch && finalMatch) {
            // HID cleanup is independent. Do not relock a restored display
            // while waiting for the final key or rectangle release.
            if (!released)
                return Wait;
            polls = 0;
            return Done;
        }
        if (!waitingForLock && alignedNow && prefsMatch && polls >= 3) {
            waitingForLock = true;
            polls = 2;
            return RestoreLock;
        }
        // Lost event or restarted controller. Keep the journal and retry.
        if (++polls > 10)
            begin();
        return Wait;
    }
    static bool aligned(int desiredMode, int desiredAngle, int mode, int screen, int touch, bool primary) {
        return desiredMode == mode && screen == desiredAngle && touch == desiredAngle && primary;
    }
};

inline bool disconnected(bool connected, int &misses) {
    if (connected)
        misses = 0;
    else if (misses < 3)
        ++misses;
    return misses == 3;
}

// On confirmed detach, stop the deck before any fallible pointer work.
// Recovery owns the marker until all preferences have been restored.
enum class Detach { StopDeck, RestorePointer };
inline Detach onConfirmedDetach(bool hasSnapshot) {
    return hasSnapshot ? Detach::StopDeck : Detach::RestorePointer;
}

// A lock notification hides the deck immediately. Two consecutive active,
// unlocked session snapshots can recover a lost unlock notification.
inline bool recoveredUnlock(bool locked, bool active, int &samples) {
    samples = (locked && active) ? samples + 1 : 0;
    return samples == 2;
}

// Journal before disabling pointer pre-positioning, and keep the marker
// across ambiguous writes until the original value is verified.
template <class Read, class Write, class Save, class Clear>
bool reconcilePointer(bool tablet, bool marked, Read read, Write write, Save save, Clear clear) {
    if (!tablet && !marked)
        return true;
    int current = read();
    if (current != 0 && current != 1)
        return false;
    int target = tablet ? 0 : 1;
    if (current != target) {
        if (tablet && !marked && !save())
            return false;
        if (!write(target) || read() != target)
            return false;
    }
    return tablet || clear();
}

struct Release {
    bool pending = false;
    template <typename Keys, typename Rect> bool flush(Keys clearKeys, Rect clearRect) {
        if (pending) {
            bool keysOK = clearKeys();
            bool rectOK = clearRect();
            pending = !(keysOK && rectOK);
        }
        return !pending;
    }
};

enum class Pause { None, Collapse, SwitchTimeout, HidFailure };

// Failed pointer updates defer snapshot retirement. Continue restoring
// display and input preferences on every poll, including rotation unlock.
enum class PointerStatus { Retry, Ready };
template <class Adjust> PointerStatus recoverPointer(Pause reason, Adjust adjust) {
    return adjust(reason == Pause::Collapse) ? PointerStatus::Ready : PointerStatus::Retry;
}

inline int rollbackMode(Pause reason, int original) { return reason == Pause::Collapse ? 1 : original; }
inline bool acceptsGesture(Pause reason) { return reason == Pause::Collapse; }

// A collapsed deck has already retired its keyboard snapshot. Its pointer
// marker is separately owned and must still be recoverable.
enum class RestorePlan { Missing, Failed, PointerOnly, Preferences };
template <class RestorePointer>
RestorePlan planRestore(bool valid, bool exists, bool marker, RestorePointer restorePointer) {
    if (marker && !restorePointer())
        return RestorePlan::Failed;
    if (valid)
        return RestorePlan::Preferences;
    if (exists)
        return RestorePlan::Failed;
    return marker ? RestorePlan::PointerOnly : RestorePlan::Missing;
}

inline bool canResume(bool paused, bool visible, bool awake, int phase, int current, bool tapped) {
    return paused && visible && awake && phase == 0 && (tapped || current == 4);
}
} // namespace opd_desktop
