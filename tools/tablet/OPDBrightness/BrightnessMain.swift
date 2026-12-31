// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Foundation

@main
struct BrightnessMain {
    @MainActor static func main() {
        let args = Array(CommandLine.arguments.dropFirst())
        do {
            if args.allSatisfy({ $0 == "--login" || $0 == "--diagnostics" || $0.hasPrefix("-psn_") }) {
                let app = NSApplication.shared
                let delegate = AppDelegate()
                app.delegate = delegate
                withExtendedLifetime(delegate) { app.run() }
                return
            }
            if args == ["--self-test"] { try BrightnessTests.run(); return }
            if args == ["--probe"] {
                print(NativeBrightnessMonitor.displayContext().rawValue)
                return
            }
            if args == ["--stats"] {
                let encoder = JSONEncoder()
                encoder.outputFormatting = [.sortedKeys]
                let bytes = try encoder.encode(ProfileStore().diagnostic())
                print(String(decoding:bytes, as:UTF8.self))
                return
            }
            let s = BrightnessSession()
            let state: BrightnessState
            if args == ["--status"] { state = try s.read() }
            else if args == ["--apply"] { state = try s.restore() }
            else if args == ["--clear"] { state = try s.remember(.clear) }
            else if args == ["--remember-current"] { state = try s.remember(.current) }
            else if args.count == 2 && args[0] == "--remember", let pct = Int32(args[1]) {
                state = try s.remember(.remember(pct))
            } else { throw BrightnessError.badCLI }
            let saved = try s.storage.load()
            let report: [String: Any] = [
                "version": 1, "enabled": state.enabled, "compMilliLux": state.mlux,
                "appliedDbv": state.dbv, "brightnessPct": state.percent, "requests": state.requests,
                "pointCount": state.profile.points.count, "savedCount": saved?.points.count ?? 0,
                "matchesSaved": saved.map { $0 == state.profile } ?? state.profile.points.isEmpty,
                "nearbyCeilingPct": state.profile.cap(at: state.mlux).map { $0.percent as Any } ?? NSNull()
            ]
            let data = try JSONSerialization.data(withJSONObject: report, options: [.sortedKeys])
            print(String(decoding: data, as: UTF8.self))
        } catch {
            FileHandle.standardError.write(Data((error.localizedDescription + "\n").utf8))
            exit(1)
        }
    }
}
