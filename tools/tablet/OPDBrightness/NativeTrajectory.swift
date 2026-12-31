// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation

// Only --diagnostics saves these counters. No absolute readings, dates,
// PID, window titles, coordinates, screenshots, keys, or event histories.
struct MonitorStats: Codable, Equatable {
    var version = 2
    var login = false
    var running = false
    var restored = false
    var eventTap = false
    var nativeBatches = 0
    var trajectories = 0
    var horizontal = 0
    var accepted = 0
    var rejected = 0
    var inactive = 0
    var short = 0
    var stale = 0
    var noWindow = 0
    var menuOnly = 0
    var noMetadata = 0
    var control = 0
    var settings = 0
    var unstable = 0
    var failures = 0
    var guarded = 0
    var readsFailed = 0
}

enum DisplayContext: String {
    case control, settings, menuOnly, noWindow, noMetadata, inactive
    var eligible: Bool { self == .control || self == .settings }
}

struct NativeTrajectory {
    struct Motion {
        let initial: BrightnessState
        let began: TimeInterval
        var lastChange: TimeInterval
        var increments: Int = 0
        var requests: UInt32 = 0
        var motionSteps = 0
        var totalDistance: Int32 = 0
        var nativeSteps = 0
        var nativeDistance: Int32 = 0
        var observedDistance: Int32 = 0
        var nativeLow: Int32 = 3515
        var nativeHigh: Int32 = 0
        var lastStepRequested = false
        var lastDBV: Int32
        var context: DisplayContext?
        var horizontal = false

        mutating func add(_ s: BrightnessState, from previous: Int32, at time: TimeInterval, delta: UInt32) {
            if delta > 0 {
                increments += 1
                requests += delta
                lastChange = time
            }
            // A count-only sample cannot retroactively claim an unrequested
            // step, even after a long pause with the pointer held down.
            if s.dbv != previous {
                let step = abs(s.dbv - previous)
                observedDistance += step // include unrequested travel through pauses
                lastStepRequested = delta > 0 && step >= 30
                if lastStepRequested {
                    nativeSteps += 1
                    nativeDistance += step
                    nativeLow = min(nativeLow, previous, s.dbv)
                    nativeHigh = max(nativeHigh, previous, s.dbv)
                }
            }
            // Hardware can apply the last request a fraction of a frame later.
            if s.dbv != lastDBV && time - lastChange <= 0.20 {
                motionSteps += 1
                totalDistance += abs(s.dbv - lastDBV)
                lastDBV = s.dbv
            }
        }

        var qualified: Bool {
            // Explicit horizontal gestures allow a short sweep contained in one
            // timer interval. The no-event fallback requires two distinct rising
            // request observations AND two actual applied panel changes.
            let moved = abs(lastDBV - initial.dbv)
            guard moved >= 30 else { return false }
            if moved * 2 < totalDistance {
                // Scrubs need at least three visible native steps spanning
                // ~3 percentage points and travelling ~6. Repeated narrow
                // jitter cannot qualify just by accumulating distance.
                return requests >= 6 && nativeSteps >= 3 && nativeHigh - nativeLow >= 105 &&
                       nativeDistance >= 210 && nativeDistance * 2 >= observedDistance && lastStepRequested
            }
            if horizontal && requests >= 2 && motionSteps > 0 { return true }
            return increments >= 2 && requests >= 3 && motionSteps >= 2
        }
    }
    // An observed button-down must have its own release. Silence is a
    // release signal only on touch systems that send no mouse events.
    private struct Press {
        let origin: CGPoint?
        let began: TimeInterval
        var horizontal = false
        var cancelled = false
    }
    private static let maximumDuration: TimeInterval = 12
    private var press: Press?
    private var horizontalUntil: TimeInterval = -.infinity
    private var prior: BrightnessState?
    private var motion: Motion?
    private(set) var source: DisplayContext?
    var tracking: Bool { motion != nil }
    var held: Bool { press != nil }

    mutating func reset() {
        prior = nil
        motion = nil
        source = nil
        horizontalUntil = -.infinity
        // A read failure or cooldown must not turn an open drag into touch.
        press?.cancelled = true
    }

    mutating func mouseDown(at point: CGPoint?, time: TimeInterval, protected: Bool = false) {
        motion = nil
        source = nil
        horizontalUntil = -.infinity
        press = Press(origin: point, began: time, cancelled: protected)
    }

    mutating func mouseDragged(to point: CGPoint?) {
        guard let origin = press?.origin, let point else { return }
        let dx = abs(point.x - origin.x), dy = abs(point.y - origin.y)
        if dx >= 3 && dx > dy { press?.horizontal = true }
    }

    mutating func mouseUp(at point: CGPoint?, time: TimeInterval) {
        guard let down = press else { return }
        defer { press = nil }
        guard !down.cancelled, time >= down.began, time - down.began <= Self.maximumDuration else {
            reset()
            return
        }
        mouseDragged(to: point)
        if press?.horizontal == true { horizontalUntil = time + 0.32 }
    }

    // One candidate per gesture. The caller still checks three stable samples.
    mutating func consume(_ state: BrightnessState, time: TimeInterval, protected: Bool,
                          stats: inout MonitorStats, leftButtonDown: () -> Bool = { true },
                          context: () -> DisplayContext) -> Bool {
        defer { prior = state }
        if let down = press, down.cancelled || time < down.began || time - down.began > Self.maximumDuration {
            // A missing mouse-up cancels the whole gesture. Never repurpose
            // the timed-out trajectory as a release, even if the button is up.
            reset()
            if !leftButtonDown() { press = nil }
            return false
        }
        let horizontal = press?.horizontal == true || time <= horizontalUntil
        guard let old = prior else { return false }
        let delta = state.requests &- old.requests
        if delta > 0 { stats.nativeBatches += 1 }
        guard !protected, state.enabled, old.enabled, old.dbv >= 175, state.dbv >= 175,
              old.profile == state.profile, delta < 4096 else {
            if delta > 0 { stats.guarded += 1 }
            motion = nil
            return false
        }
        if let m = motion, time < m.began || time - m.began > Self.maximumDuration ||
            (!held && !horizontal && time - m.lastChange > 1.5) {
            stats.rejected += 1
            motion = nil
        }
        if motion == nil && delta > 0 {
            motion = Motion(initial: old, began: time, lastChange: time, lastDBV: old.dbv)
        }
        guard var burst = motion else { return false }
        burst.add(state, from: old.dbv, at: time, delta: delta)
        if horizontal { burst.horizontal = true }
        let silence = time - burst.lastChange
        // Never enumerate windows in an idle loop. Probe at qualification and
        // again at release to reject closed or switched panels.
        if burst.qualified && burst.context == nil { burst.context = context() }
        motion = burst
        guard silence >= 0.18, !held else { return false }
        if !burst.qualified && silence < 0.36 { return false }
        if !state.canRemember && silence < 1.0 { return false }
        motion = nil
        if !burst.qualified { stats.short += 1; return false }
        stats.trajectories += 1
        if burst.horizontal { stats.horizontal += 1 }
        let atRelease = context()
        if burst.context != atRelease {
            stats.rejected += 1
            return false
        }
        switch atRelease {
        case .inactive: stats.inactive += 1; return false
        case .menuOnly: stats.menuOnly += 1; return false
        case .noWindow: stats.noWindow += 1; return false
        case .noMetadata: stats.noMetadata += 1; return false
        case .control: stats.control += 1
        case .settings: stats.settings += 1
        }
        guard state.canRemember else { stats.stale += 1; return false }
        guard state.dbv == burst.lastDBV else { stats.unstable += 1; return false }
        source = atRelease
        return true
    }
}
