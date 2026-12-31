// SPDX-License-Identifier: BSD-2-Clause-Patent
import Combine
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
        // A new slider target arriving before the last retry gets its own budget.
        relaunch.set(4500)
        writes.removeAll()
        busy = 4
        relaunch.preview(4800)
        for _ in 0..<3 { await relaunch.pending?.value }
        precondition(writes == [4800, 4800, 4800])
        relaunch.preview(5100)
        while let task = relaunch.pending { await task.value }
        precondition(writes == [4800, 4800, 4800, 5100, 5100] && panel == 5100 && !relaunch.failed)

        // Cancel a busy launch restore when the panel is already off.
        panel = 0
        busy = 5
        let restoring = make()
        restoring.start()
        precondition(restoring.pending != nil && restoring.enabled)
        writes.removeAll()
        restoring.set(0)
        while let task = restoring.pending { await task.value }
        precondition(!restoring.enabled && !restoring.failed && panel == 0 && !prefs.bool(forKey: "panelColourEnabled"))
        writes.removeAll()
        let cancelled = make()
        cancelled.start()
        precondition(!cancelled.enabled && writes.isEmpty)
        // A failed launch restore must be visible and cancellable while off.
        cancelled.set(5100)
        panel = 0
        busy = 4
        writes.removeAll()
        let exhausted = make()
        exhausted.start()
        while let task = exhausted.pending { await task.value }
        precondition(writes == [5100, 5100, 5100, 5100] && exhausted.failed && !exhausted.enabled)
        precondition(prefs.bool(forKey: "panelColourEnabled"))
        writes.removeAll()
        precondition(exhausted.canCancelRestore)
        exhausted.cancelRestore()
        precondition(!exhausted.canCancelRestore && !exhausted.failed)
        let later = make()
        later.start()
        precondition(!later.enabled && writes.isEmpty && !prefs.bool(forKey: "panelColourEnabled"))
        // Direct scanout has stopped. Failed off keeps the old preference
        // until the user explicitly cancels it without a hardware write.
        later.set(5100)
        busy = 100
        writes.removeAll()
        later.set(0)
        while let task = later.pending { await task.value }
        precondition(later.canCancelRestore && later.enabled && later.failed)
        later.cancelRestore()
        precondition(!later.canCancelRestore && later.enabled && panel == 5100)
        precondition(writes == [0, 0, 0, 0] && !prefs.bool(forKey: "panelColourEnabled"))
        writes.removeAll()
        panel = 0
        let afterUndo = make()
        afterUndo.start()
        precondition(writes.isEmpty && !afterUndo.enabled)
        busy = 0
        // Serial and sysctl accept individual kelvins below neutral.
        for k in 6931...6939 {
            panel = k
            afterUndo.refresh()
            precondition(afterUndo.enabled && afterUndo.kelvin == k)
            afterUndo.set(0)
            afterUndo.set(afterUndo.kelvin)
            precondition(panel == k && prefs.integer(forKey: "panelColourKelvin") == k)
        }
        // App warm restart while the panel already holds the saved colour must not
        // issue a redundant write (which would fail with EBUSY if the screen is asleep).
        panel = 5100
        busy = 0
        afterUndo.set(5100)
        writes.removeAll()
        busy = 4
        let warm = make()
        warm.start()
        while let task = warm.pending { await task.value }
        precondition(writes.isEmpty && warm.enabled && warm.kelvin == 5100 && !warm.failed && warm.restoresAtLaunch)
        // Refreshing when external state has not changed must keep a launch failure visible,
        // while an external change clears the stale failure banner.
        panel = 0
        busy = 4
        writes.removeAll()
        let ext = make()
        var restoreHistory = [Bool]()
        let restoreCancellable = ext.$restoresAtLaunch.sink { restoreHistory.append($0) }
        defer { restoreCancellable.cancel() }
        ext.start()
        while let task = ext.pending { await task.value }
        precondition(ext.failed && !ext.enabled && ext.restoresAtLaunch)
        ext.refresh()
        precondition(ext.failed && !ext.enabled)
        panel = 5100
        ext.refresh()
        precondition(!ext.failed && ext.enabled && ext.kelvin == 5100)
        // Cancelling restore publishes false via @Published restoresAtLaunch, and a later write publishes true.
        busy = 4
        ext.set(0)
        while let task = ext.pending { await task.value }
        precondition(ext.failed && ext.canCancelRestore)
        // A transient unavailable readback (5100 -> nil -> 5100) must not clear
        // the unresolved off failure or drop the cancel-restore action.
        panel = nil
        ext.refresh()
        precondition(!ext.available && ext.failed && ext.canCancelRestore)
        panel = 5100
        ext.refresh()
        precondition(ext.available && ext.enabled && ext.kelvin == 5100 && ext.failed && ext.canCancelRestore)
        ext.cancelRestore()
        precondition(!ext.restoresAtLaunch && !ext.failed)
        busy = 0
        ext.set(5100)
        precondition(ext.restoresAtLaunch && restoreHistory.suffix(2) == [false, true])
        // Non-EBUSY errors (e.g. EINVAL) fail immediately without retrying.
        writes.removeAll()
        let einvalObj = OPDPanelColour(defaults: prefs, read: { panel }, write: { k in
            writes.append(k)
            return EINVAL
        })
        einvalObj.start()
        writes.removeAll()
        einvalObj.set(4800)
        precondition(einvalObj.pending == nil && writes == [4800] && einvalObj.failed)
        print("panel_colour_swift_test: ok")
    }
}
