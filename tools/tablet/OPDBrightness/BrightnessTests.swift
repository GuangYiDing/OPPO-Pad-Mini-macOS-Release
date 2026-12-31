// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation
import Darwin

// Pure host tests. No app, event monitor, sysctl, or real user profile is used.
enum BrightnessTests {
    struct Failed: LocalizedError {
        let reason: String
        var errorDescription: String? { "FAIL: " + reason }
    }
    private static func verify(_ ok: Bool, _ why: String) throws { if !ok { throw Failed(reason: why) } }
    private static func rejects(_ check: () throws -> Void) throws {
        do { try check() } catch { return }
        throw Failed(reason: "negative test accepted")
    }
    private static func sample(_ enabled: Bool = true, dbv: Int32 = 879, mlux: Int32 = 105_000,
                               requests: Int32 = 45) -> [Int32] {
        [1, 0, mlux, dbv, enabled ? 1 : 0, 0, 0, requests] + Array(repeating: 0, count: 16)
    }
    private final class MockTransport: BrightnessTransport {
        var words = sample(false)
        var commands: [Int32] = []
        var lastRequest: [Int32] = []
        var beforeWrite: [Int32]?
        var switches = 0
        var fail = false
        func exchange(_ command: ProfileCommand?) throws -> BrightnessState {
            if let command {
                if fail { throw BrightnessError.full }
                let input = try command.words()
                commands.append(input[1])
                lastRequest = input
                if let next = beforeWrite {
                    words = next // after userspace's final read, before kernel commit
                    beforeWrite = nil
                }
                if input[1] == 5 {
                    guard input[4] == 1, words[4] == 1, input[3] == words[3],
                          input[6...] == words[6...], words[2] >= 0,
                          abs(input[2] - words[2]) <= max(12_000, input[2] / 5)
                    else { throw BrightnessError.from(ECANCELED) }
                }
                if input[1] == 1 || input[1] == 4 {
                    words[6] = input[6]
                    words[8...] = input[8...]
                } else {
                    words[6] = 1
                    words[8] = words[2]
                    words[9] = words[3]
                }
            }
            return try BrightnessState(words)
        }
        func switchALS(_ enabled: Bool) throws { switches += 1 }
    }
    private static func testPointer() throws {
        var tracker = NativeTrajectory()
        var stats = MonitorStats()
        let start = CGPoint(x: 40, y: 60)
        let middle = CGPoint(x: 80, y: 60)
        let end = CGPoint(x: 110, y: 61)
        func poll(_ time: Double, _ dbv: Int32, _ count: Int32, down: Bool = true) throws -> Bool {
            try tracker.consume(BrightnessState(sample(dbv: dbv, requests: count)), time: time,
                                protected: false, stats: &stats, leftButtonDown: { down }) { .control }
        }
        _ = try poll(0, 1089, 19)
        tracker.mouseDown(at: start, time: 0.01)
        tracker.mouseDragged(to: middle)
        _ = try poll(0.1, 906, 24)
        for time in [0.35, 0.95, 1.15, 1.40] {
            try verify(try !poll(time, 906, 24) && tracker.held, "stationary drag is still held")
        }
        tracker.mouseDragged(to: end)
        try verify(try !poll(1.45, 736, 26) && !poll(1.75, 736, 26), "no intermediate save")
        tracker.mouseUp(at: end, time: 1.8)
        try verify(try !tracker.held && poll(1.85, 736, 26) && !poll(2.1, 736, 26), "one final release")

        // With no coordinate metadata, mouse-down still blocks the touch fallback.
        tracker.mouseDown(at: nil, time: 3)
        _ = try poll(3.1, 906, 29)
        _ = try poll(3.2, 1089, 31)
        try verify(try !poll(4.5, 1089, 31), "down without usable coordinates")
        try verify(try !poll(15.1, 1089, 31) && !tracker.tracking && tracker.held, "held beyond timeout")
        try verify(try !poll(15.2, 1089, 31, down: false) && !tracker.held, "lost up cancels the gesture")
        tracker.mouseUp(at: nil, time: 15.3)
        try verify(try !poll(15.4, 1089, 31), "late up cannot resurrect a cancelled gesture")
        _ = try poll(15.5, 906, 34)
        _ = try poll(15.6, 736, 36)
        try verify(try poll(15.9, 736, 36), "fresh touch sweep after missing mouse-up")

        for delayedTail in [false, true] {
            tracker.reset()
            _ = try poll(16, 949, 1)
            tracker.mouseDown(at: start, time: 16.01)
            tracker.mouseDragged(to: middle)
            _ = try poll(16.1, 1265, 17)
            _ = try poll(16.2, 703, 147)
            _ = try poll(16.3, 1370, 204)
            _ = try poll(16.4, 1195, 255)
            let last: Int32 = delayedTail ? 1090 : 1195
            try verify(try !poll(16.8, last, 255) && !poll(16.9, last, 256), "no save while scrubbing")
            tracker.mouseUp(at: end, time: 17)
            try verify(try poll(17.2, last, 256) == !delayedTail, "held scrub and unrequested tail")
        }
        tracker.reset()
        _ = try poll(18, 949, 1)
        tracker.mouseDown(at: start, time: 18.01)
        tracker.mouseDragged(to: middle)
        _ = try poll(18.1, 1054, 3)
        _ = try poll(18.2, 949, 5)
        _ = try poll(18.5, 703, 5)
        _ = try poll(18.6, 1195, 5)
        _ = try poll(18.7, 984, 7)
        tracker.mouseUp(at: end, time: 18.8)
        try verify(try !poll(19, 984, 7), "unrequested motion during a pause dominates travel")
    }

    static func run() throws {
        try testPointer()
        let file = FileManager.default
        let scratch = file.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        try file.createDirectory(at: scratch, withIntermediateDirectories: false,
                                 attributes: [.posixPermissions: 0o700])
        defer { try? file.removeItem(at: scratch) }
        let folder = scratch.appendingPathComponent("private", isDirectory: true)
        let store = ProfileStore(directory: folder)
        let mock = MockTransport()
        let s = BrightnessSession(driver: mock, storage: store)
        _ = try s.restore()
        try verify(mock.commands.isEmpty && !file.fileExists(atPath: folder.path), "absent profile must be inert")
        let learned = try s.remember(.current)
        let saved = try store.load()
        try verify(learned.profile == saved && !learned.enabled && mock.commands == [3], "manual learn while off")
        let config = folder.appendingPathComponent("profile.json")
        for (url, mode) in [(folder, 0o700), (config, 0o600)] {
            let attrs = try file.attributesOfItem(atPath: url.path)
            try verify((attrs[.posixPermissions] as? NSNumber)?.intValue == mode, "private storage")
        }
        _ = try s.restore()
        try verify(mock.commands == [3], "idempotent restore")
        // A CLI process can arrive before the login agent restores the table.
        mock.words = sample(false, mlux: 205_000)
        try rejects { _ = try s.remember(.current) }
        try rejects { _ = try s.remember(.remember(30)) }
        mock.words = sample(mlux: 205_000)
        let uninitialized = ReleaseCheck(start: try s.read())
        try rejects { _ = try s.remember(.current, matching: uninitialized) }
        try verify(try store.load() == saved && mock.commands == [3], "retain saved points before restore")
        mock.words = sample(false)
        let restored = try s.restore()
        try verify(mock.commands == [3, 1] && !restored.enabled && restored.profile == saved, "restore without enabling")
        mock.fail = true
        try rejects { _ = try s.remember(.clear) }
        try verify(try store.load() == saved, "failed command must not erase")
        mock.fail = false
        _ = try s.remember(.clear)
        try verify(try store.load()?.points.isEmpty == true, "clear")
        try verify(mock.switches == 0 && mock.commands == [3, 1, 4], "no implicit switch")
        try file.setAttributes([.posixPermissions: 0o644], ofItemAtPath: config.path)
        try rejects { _ = try store.load() }
        try file.removeItem(at: config)
        try file.createSymbolicLink(at: config, withDestinationURL: scratch)
        try rejects { _ = try store.load() }
        try file.removeItem(at: config)
        try Data("{}".utf8).write(to: config)
        try file.setAttributes([.posixPermissions: 0o600], ofItemAtPath: config.path)
        try rejects { _ = try s.restore() }
        try rejects { _ = try s.remember(.current) }
        try verify(try Data(contentsOf: config) == Data("{}".utf8), "do not overwrite unreadable profiles")
        _ = try s.remember(.clear)
        try verify(try store.load()?.points.isEmpty == true, "explicit clear remains available")
        let good = try ProfileCommand.remember(25).words()
        try verify(good == [1, 2, 0, 0, 0, 25] + [Int32](repeating: 0, count: 18), "command layout")
        try rejects { _ = try ProfileCommand.remember(4).words() }
        try rejects { _ = try ProfileCommand.remember(101).words() }
        try rejects { _ = try BrightnessState([1, 0]) }
        for (offset, bad) in [(0, 2), (1, 3), (2, -2), (3, 3516), (4, 2), (6, 9)] {
            var a = sample()
            a[offset] = Int32(bad)
            try rejects { _ = try BrightnessState(a) }
        }
        let data = BrightnessProfile(points: [.init(mlux: 105000, dbv: 879), .init(mlux: 135000, dbv: 702)])
        let words = try ProfileCommand.load(data).words()
        try verify(words.count == 24 && words[7] == 0 && words[6] == 2 &&
                   Array(words[8..<12]) == [105000,879,135000,702], "full table")
        try verify(data.cap(at: 110000)?.percent == 20 && data.cap(at: 84000)?.percent == 25 &&
                   data.cap(at: 83999) == nil, "overlap and radius")
        try rejects { _ = try BrightnessProfile(points: data.points.reversed()).validated() }
        try rejects { _ = try BrightnessProfile(points: [.init(mlux: 0, dbv: 175)]).validated() }
        try rejects { _ = try BrightnessProfile(points: [.init(mlux: 100_000, dbv: 440),
                                                           .init(mlux: 125_000, dbv: 600)]).validated() }
        var snapshot = sample(requests: -2)
        snapshot[6] = 2
        snapshot[8...11] = [105_000, 879, 135_000, 702]
        let conditional = try ProfileCommand.conditionalCurrent(BrightnessState(snapshot)).words()
        snapshot[1] = 5
        try verify(conditional == snapshot, "conditional request preserves profile and counter bits")
        for bad in [sample(false), sample(mlux: -1), sample(dbv: 0)] {
            try rejects { _ = try ProfileCommand.conditionalCurrent(BrightnessState(bad)).words() }
        }
        let a = try BrightnessState(sample())
        var check = ReleaseCheck(start: a)
        try verify(check.observe(a) == .wait && check.observe(a) == .wait && check.observe(a) == .save, "stable release")
        for candidate in [sample(false), sample(mlux: -1), sample(mlux: 140000), sample(requests: 46)] {
            var trial = ReleaseCheck(start: a)
            try verify(try trial.observe(BrightnessState(candidate)) == .cancel, "invalid release")
        }
        // A second writer can clear the table or change brightness after release
        // without touching the system slider's native counter.
        var replaced = sample()
        replaced[6] = 1
        replaced[8] = 100_000
        replaced[9] = 750
        for changed in [sample(dbv: 800), replaced] {
            var check = ReleaseCheck(start: a)
            _ = check.observe(a)
            _ = check.observe(a)
            try verify(try check.observe(BrightnessState(changed)) == .cancel, "changed release must cancel")
        }
        let before = mock.commands
        mock.words = sample(requests: 46)
        try rejects { _ = try s.remember(.current, matching: check) }
        try verify(mock.commands == before, "no write after a last-moment native request")
        try store.withWriter {
            try rejects { _ = try s.remember(.current) }
        }
        try verify(mock.commands == before, "no concurrent writes")
        let onDisk = try Data(contentsOf: config)
        for changed in [sample(requests: 46), sample(false), sample(dbv: 800), sample(mlux: 140_000), replaced] {
            mock.words = sample()
            mock.beforeWrite = changed
            do {
                _ = try s.remember(.current, matching: check)
                throw Failed(reason: "change between final read and write must abort")
            } catch BrightnessError.interrupted {}
            try verify(try mock.words == changed && Data(contentsOf: config) == onDisk, "cancel leaves state untouched")
        }
        mock.words = sample(mlux: 106_000)
        _ = try s.remember(.current, matching: check)
        try verify(mock.lastRequest == [1, 5, 105_000, 879, 1, 0, 0, 45] + [Int32](repeating: 0, count: 16)
                   && mock.switches == 0, "use the original candidate even when the last lux sample drifts")
        try verify(try store.diagnostic() == nil, "no diagnostics created by default")
        try verify(try BrightnessState(sample(requests: -1)).requests == UInt32.max, "counter wrap")
        // Synthetic intermediate values exercise the no-mouse path, not a hardware replay.
        func replay(_ context: DisplayContext, _ trace: [[Int32]], blocked: Bool = false,
                    gesture: Bool = false, releasedIn: DisplayContext? = nil) throws -> (Bool, MonitorStats, Int) {
            var tracker = NativeTrajectory()
            var stats = MonitorStats()
            var probes = 0
            var count = 0
            var marks = trace
            marks += Array(repeating: trace.last!, count: 16)
            for (index, words) in marks.enumerated() {
                if gesture && index == 1 {
                    tracker.mouseDown(at: CGPoint(x: 0, y: 0), time: 0.01)
                    tracker.mouseUp(at: CGPoint(x: 20, y: 0), time: 0.07)
                }
                let event = tracker.consume(try BrightnessState(words), time: Double(index) * 0.09,
                    protected: blocked, stats: &stats) {
                    probes += 1
                    return probes > 1 ? (releasedIn ?? context) : context
                }
                if event { count += 1 }
            }
            try verify(count <= 1, "one commit per gesture")
            return (count == 1, stats, probes)
        }
        let trace = [sample(dbv: 1089, mlux: -1, requests: 19), sample(dbv: 1020, mlux: -1, requests: 27),
                     sample(dbv: 906, requests: 55), sample(dbv: 736, requests: 77)]
        let positive = try replay(.control, trace)
        try verify(positive.0 && positive.1.control == 1 && positive.2 == 2, "no NSEvent sweep")
        try verify(try !replay(.control, trace, releasedIn: .noWindow).0, "panel closed before release")
        try verify(try !replay(.control, trace, releasedIn: .settings).0, "panel changed before release")
        try verify(try replay(.settings, trace).0, "foreground Settings")
        try verify(try !replay(.control, trace, blocked: true).0, "login/wake guard")
        for source: DisplayContext in [.menuOnly, .noMetadata, .noWindow, .inactive] {
            try verify(try !replay(source, trace).0, "ineligible context")
            try verify(try !replay(source, trace, releasedIn: .control).0, "late panel cannot claim an unrelated sweep")
            try verify(try !replay(source, trace, releasedIn: .settings).0, "late Settings cannot claim an unrelated sweep")
        }
        let volume = try replay(.control, Array(repeating: trace[0], count: 22), gesture: true)
        try verify(!volume.0 && volume.2 == 0, "volume drag: no queries, no learning")
        let ramp = try replay(.control, trace.map { a in var b = a; b[7] = 5; return b })
        try verify(!ramp.0 && ramp.2 == 0, "ALS ramp: no queries")
        let single = try replay(.control, [trace[0], trace[3]])
        try verify(!single.0 && single.2 == 0, "single burst requires a real gesture")
        try verify(try replay(.control, [trace[0], trace[3]], gesture: true).0, "physical gesture")
        let stale = try replay(.control, trace.map { a in var b = a; b[2] = -1; return b })
        try verify(!stale.0 && stale.1.stale == 1, "stale after motion")
        let inactive = try replay(.control, trace.map { a in var b = a; b[4] = 0; return b })
        try verify(!inactive.0 && inactive.2 == 0, "disabled throughout")
        let drift = try replay(.control, trace + [sample(dbv: 1089, requests: 86)])
        try verify(!drift.0, "reverse to origin")
        // A deliberate scrub can cross the starting level several times.
        // Only the final level should survive, including on touch-only panels.
        let scrub = [sample(dbv: 949, requests: 1), sample(dbv: 1265, requests: 17),
                     sample(dbv: 703, requests: 147), sample(dbv: 1370, requests: 204),
                     sample(dbv: 1195, requests: 255), sample(dbv: 1195, requests: 305)]
        try verify(try replay(.control, scrub).0, "touch scrub with a distinct final level")
        try verify(try replay(.settings, scrub, gesture: true).0, "pointer scrub")
        try verify(try !replay(.control, scrub, releasedIn: .settings).0, "scrub switched panels")
        try verify(try !replay(.control, scrub + [sample(dbv: 978, requests: 311)]).0, "near origin")
        try verify(try !replay(.control, scrub + [sample(dbv: 1090, requests: 305)]).0, "unrequested return")
        let noise = [sample(dbv: 950, requests: 1), sample(dbv: 986, requests: 8),
                     sample(dbv: 950, requests: 13), sample(dbv: 986, requests: 20)]
        try verify(try !replay(.control, noise).0, "narrow back-and-forth noise")
        let jitter = (0..<8).map { sample(dbv: $0.isMultiple(of: 2) ? 949 : 984, requests: Int32($0 + 1)) }
        try verify(try !replay(.control, jitter).0, "long one-percent oscillation")
        let tail = [sample(dbv: 1090, requests: 305), sample(dbv: 1090, requests: 306)]
        try verify(try !replay(.control, scrub + tail).0, "count alone cannot claim a previous step")
        let tiny = [sample(dbv: 1090, requests: 305), sample(dbv: 1091, requests: 306)]
        try verify(try !replay(.control, scrub + tiny).0, "a tiny final step cannot confirm a tail")
        let weak = [sample(dbv: 950, requests: 1), sample(dbv: 1265, requests: 2),
                    sample(dbv: 703, requests: 3), sample(dbv: 1195, requests: 4)]
        try verify(try !replay(.control, weak).0, "sparse unconfirmed reversals")
        let midOff = try replay(.control, trace + [sample(false, dbv: 736, requests: 77)])
        try verify(!midOff.0, "disabled while moving")
        let noMotion = try replay(.control, trace.map { a in var b = a; b[3] = 736; return b })
        try verify(!noMotion.0 && noMotion.2 == 0, "native count only")
        let profileBackup = try Data(contentsOf: config)
        try store.diagnostic(positive.1)
        try verify(try store.diagnostic() == positive.1, "counters roundtrip")
        try verify(try Data(contentsOf: config) == profileBackup, "counters isolated")
        print("PASS pointer: pause, continued drag, mouse-up, missing release, touch recovery")
        print("PASS v2: synthetic request path, current and stale light, Settings, login/wake, disabled, volume, ramp, reversals, privacy")
        print("PASS release: conditional save rejects changes after final read, serialized writers, restore conflicts")
        print("PASS offline: 96-byte ABI, bounds, profile privacy, restore/clear, no forced ALS, release stability, failed writes")
    }
}
