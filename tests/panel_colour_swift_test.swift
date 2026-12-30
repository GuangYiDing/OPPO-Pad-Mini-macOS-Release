// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation

@main
struct PanelColourTests {
    @MainActor static func main() async {
        // Panel limits from the serial interface. Issue #403 tested 4500, 4800, 5000 and 5100 K.
        let suite = "opd-colour-test-" + UUID().uuidString
        let prefs = UserDefaults(suiteName: suite)!
        defer { prefs.removePersistentDomain(forName: suite) }
        var panel: Int? = 0
        var writes = [Int]()
        var busy = 0
        func make() -> OPDPanelColour {
            OPDPanelColour(defaults: prefs, read: { panel }, write: { k in
                writes.append(k)
                if busy > 0 { busy -= 1; return EBUSY }
                panel = k
                return 0
            })
        }
        let first = make()
        first.start()
        precondition(first.available && !first.enabled && writes.isEmpty)
        first.set(4500)
        first.preview(4800)
        first.preview(5000)
        first.preview(5100)
        while let task = first.pending { await task.value }
        precondition(writes == [4500, 5100] && panel == 5100)
        panel = 0
        busy = 1
        let next = make()
        next.start()
        while let task = next.pending { await task.value }
        precondition(next.enabled && next.kelvin == 5100 && panel == 5100)
        next.preview(4800)
        next.set(0)
        try? await Task.sleep(nanoseconds: 100_000_000)
        precondition(panel == 0 && writes.last == 0)
        writes.removeAll()
        let off = make()
        off.start()
        precondition(!off.enabled && off.kelvin == 5100 && writes.isEmpty)
        off.set(5100)
        panel = nil
        let legacy = make()
        legacy.start()
        precondition(!legacy.available && writes == [5100])
        // Off failing with 4x EBUSY must keep UI, panel and persisted restore flag consistent.
        panel = 0
        busy = 0
        let retry = make()
        retry.start()
        retry.set(5100)
        precondition(retry.enabled && retry.kelvin == 5100 && panel == 5100 && prefs.bool(forKey: "panelColourEnabled"))
        writes.removeAll()
        busy = 4
        retry.set(0)
        while let task = retry.pending { await task.value }
        precondition(writes == [0, 0, 0, 0])
        precondition(retry.failed && retry.enabled && retry.kelvin == 5100 && panel == 5100)
        precondition(prefs.bool(forKey: "panelColourEnabled"))
        panel = 0
        writes.removeAll()
        let relaunch = make()
        relaunch.start()
        precondition(writes == [5100] && relaunch.enabled && relaunch.kelvin == 5100 && panel == 5100)
        relaunch.set(0)
        precondition(!relaunch.failed && !relaunch.enabled && panel == 0 && !prefs.bool(forKey: "panelColourEnabled"))
        print("panel_colour_swift_test: ok")
    }
}
