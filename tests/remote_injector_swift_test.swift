// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile the production injector; only the OS pasteboard/HID boundaries are fakes.
// Oracles: changeCount ownership contract, the advertised 64-plan capacity, and
// M21 same-batch ordering (a ⌘V riding behind pending text must paste the
// typed text first, then the USER's clipboard — live repro: "QW"+⌘V pasted
// "QW" twice because the restore ran only after the whole batch).
import Foundation

final class NSPasteboard {
    struct PasteboardType: Hashable {
        let rawValue: String
        init(_ value: String) { rawValue = value }
        static let string = PasteboardType("public.utf8-plain-text")
    }
    static let general = NSPasteboard()
    private var contents: [PasteboardType: Data] = [:]
    private(set) var changeCount = 1
    var types: [PasteboardType]? { Array(contents.keys) }
    func data(forType type: PasteboardType) -> Data? { contents[type] }
    @discardableResult func clearContents() -> Int { contents = [:]; changeCount += 1; return changeCount }
    @discardableResult func setData(_ data: Data, forType type: PasteboardType) -> Bool {
        contents[type] = data; changeCount += 1; return true
    }
    @discardableResult func setString(_ text: String, forType type: PasteboardType) -> Bool {
        setData(Data(text.utf8), forType: type)
    }
}

public final class OPDTouchBridge {
    var onKey: (() -> Void)?
    private(set) var taps = 0
    func sendKeyStateMods(_ mods: UInt8, keys: UnsafePointer<UInt8>?, count: UInt32) -> Bool {
        taps += 1; onKey?(); return true
    }
    func clearAllKeys() -> Bool { true }
}
func opdKbdPerfLog(_ message: String) {}

@main struct RemoteInjectorTest {
    static func main() {
        var failures = 0
        func check(_ ok: Bool, _ message: String) {
            if !ok { failures += 1; fputs("FAIL: \(message)\n", stderr) }
        }
        let bridge = OPDTouchBridge()
        let injector = OPDRemoteInjector(bridge: bridge)
        let pb = NSPasteboard.general
        pb.setString("old copy", forType: .string)
        bridge.onKey = { pb.clearContents(); pb.setString("new copy", forType: .string) }
        injector.execute([.typeText("typed")])
        injector.drain()
        check(pb.data(forType: .string) == Data("new copy".utf8),
              "a copy after our write but before paste settles must survive restoration")

        pb.clearContents(); pb.setString("A", forType: .string)
        var pasteNumber = 0
        bridge.onKey = {
            pasteNumber += 1
            if pasteNumber == 1 { pb.clearContents(); pb.setString("B", forType: .string) }
        }
        injector.execute([.typeText("first"), .typeText("second")])
        injector.drain()
        check(pb.data(forType: .string) == Data("B".utf8),
              "a newer copy between text plans becomes the restoration snapshot")
        bridge.onKey = nil

        // M21 (Issue 1): pending text + ⌘V in the SAME batch — the page's
        // realtime keys ride behind pending text (M12), so a Cmd+V right
        // after typing used to paste the borrowed typed text TWICE (the
        // restore ran only after the whole batch). Each tap records what the
        // target app pastes at tap time.
        pb.clearContents(); pb.setString("ZZMARK", forType: .string)
        var pasted: [String] = []
        bridge.onKey = {
            if let d = pb.data(forType: .string) { pasted.append(String(data: d, encoding: .utf8) ?? "") }
        }
        injector.execute([.typeText("QW"), .keyPress(mods: 0x08, usage: 0x19)])
        injector.drain()
        check(pasted == ["QW", "ZZMARK"],
              "⌘V after typed text pastes the typed text first, then the user's clipboard (no double paste)")

        // M21 (Issue 1, coverage): the full interaction chain — early restore
        // before an in-batch key, re-snapshot of the restored clipboard before
        // the NEXT text plan, end-of-batch restore, and restore before a
        // clearAll. Pre-fix this batch pasted ["QW","QW","EE"] (double paste).
        pb.clearContents(); pb.setString("ZZMARK", forType: .string)
        pasted = []
        injector.execute([.typeText("QW"), .keyPress(mods: 0x08, usage: 0x19), .typeText("EE"), .clearAll])
        injector.drain()
        check(pasted == ["QW", "ZZMARK", "EE"],
              "typed text, then the user's clipboard for the in-batch ⌘V, then the next text — all in order")
        check(pb.data(forType: .string) == Data("ZZMARK".utf8),
              "the user's clipboard survives the whole mixed batch")
        let entered = DispatchSemaphore(value: 0), unblock = DispatchSemaphore(value: 0)
        let base = bridge.taps
        bridge.onKey = {
            if bridge.taps == base + 1 { entered.signal(); unblock.wait() }
        }
        injector.execute([.keyPress(mods: 0, usage: 4)])
        check(entered.wait(timeout: .now() + 2) == .success, "worker reached deterministic barrier")
        for _ in 0..<65 { injector.execute([.keyPress(mods: 0, usage: 4)]) }
        unblock.signal()
        injector.drain()
        check(bridge.taps - base <= OPDRemoteInjector.maxQueuedPlans,
              "64-plan capacity includes running and waiting work")
        check(bridge.taps - base == OPDRemoteInjector.maxQueuedPlans,
              "available capacity is usable without early drops")

        // Release during a running batch cancels its remaining plans and all
        // waiting old-owner work, then orders the release before new input.
        let planQueue = OPDRemotePlanQueue(limit: 4)
        let started = DispatchSemaphore(value: 0), resume = DispatchSemaphore(value: 0)
        var executed: [OPDRemoteInjectionPlan] = []
        let key: OPDRemoteInjectionPlan = .keyPress(mods: 0, usage: 4)
        planQueue.submit([key, key]) { plans, current in
            executed.append(plans[0]); started.signal(); resume.wait()
            if current() { executed.append(plans[1]) }
        }
        check(started.wait(timeout: .now() + 2) == .success, "cancellation worker reached barrier")
        planQueue.submit([key]) { plans, _ in executed += plans }
        planQueue.submit([.clearAll]) { plans, _ in executed += plans }
        let newKey: OPDRemoteInjectionPlan = .keyPress(mods: 0, usage: 5)
        planQueue.submit([newKey]) { plans, _ in executed += plans }
        resume.signal(); planQueue.drain()
        check(executed == [key, .clearAll, newKey], "release cancels stale plans and preserves new-owner FIFO")
        if failures != 0 { exit(1) }
        print("PASS: remote_injector_swift_test (production admission + intervening clipboard copy + M21 same-batch ⌘V ordering: typed-then-user-clipboard, full mixed-batch chain)")
    }
}
