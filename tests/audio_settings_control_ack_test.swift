// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual settings store, simulated delayed backend. No system audio changes.
import Foundation

private final class DelayedBridge: OPDAudioXControlBridge, @unchecked Sendable {
    private let lock = NSLock()
    private var applied = false
    private var desired = false
    private var deadline = 0.0
    private var policy = 0 // normal, no acknowledgement, command failure
    private var calls = 0

    func setPolicy(_ value: Int) { lock.lock(); policy=value; lock.unlock() }
    func commandCount() -> Int { lock.lock(); defer { lock.unlock() }; return calls }
    func ctlBinaryURL() -> URL? { URL(fileURLWithPath:"/nonexistent/test") }
    func readStatusFile() -> OPDAudioXStatus? {
        lock.lock(); defer { lock.unlock() }
        if policy == 0 && ProcessInfo.processInfo.systemUptime >= deadline { applied=desired }
        return OPDAudioXStatus(alive:true,scene:.music,bypass:applied)
    }
    func readControlFile() -> OPDAudioXControlFile.State? {
        lock.lock(); defer { lock.unlock() }
        return OPDAudioXControlFile.State(scene:.music,bypass:desired)
    }
    func runCtl(args:[String]) -> OPDAudioXCommandOutcome {
        lock.lock(); defer { lock.unlock() }
        precondition(args.first=="bypass" && args.count==2)
        calls += 1
        if policy == 2 { return .init(ok:false,output:"test command failure") }
        desired=args[1]=="on"
        deadline=ProcessInfo.processInfo.systemUptime+0.50
        return .init(ok:true,output:"written, not yet applied")
    }
    func currentDefaultOutputRoute() -> OPDAudioXOutputRoute { .audiox }
    func readSmartPAKernelStatus() -> OPDSmartPAKernelStatus { .init() }
}

@main struct AudioSettingsControlAckTests {
    @MainActor static func wait(_ condition: @escaping () -> Bool) async {
        for _ in 0..<150 {
            if condition() { return }
            try? await Task.sleep(nanoseconds:20_000_000)
        }
        preconditionFailure("store did not settle")
    }
    @MainActor static func main() async {
        let bridge=DelayedBridge()
        let store=OPDAudioSettingsStore(bridge:bridge)
        store.refresh()
        await wait { store.availability == .ready }
        precondition(!store.bypass)
        // Disable: first click instantly changes binding; refresh cannot rewind it.
        store.setEffectEnabled(false)
        precondition(store.bypass && store.isBusy)
        store.refresh()
        try? await Task.sleep(nanoseconds:250_000_000)
        precondition(store.bypass && store.isBusy && store.feedbackMessage == nil)
        await wait { !store.isBusy }
        precondition(store.bypass && !store.feedbackIsError && bridge.commandCount()==1)
        precondition(store.status?.bypass == true)
        // Enable: one click, same delayed confirmation.
        store.setEffectEnabled(true)
        precondition(!store.bypass && store.isBusy)
        await wait { !store.isBusy }
        precondition(!store.bypass && !store.feedbackIsError && bridge.commandCount()==2)
        precondition(store.status?.bypass == false)
        // Control file may hold the desired value but stale daemon status must
        // not be considered success. UI rolls back after bounded timeout.
        bridge.setPolicy(1)
        store.setEffectEnabled(false)
        precondition(store.bypass)
        await wait { !store.isBusy }
        precondition(!store.bypass && store.feedbackIsError && bridge.commandCount()==3)
        // A failed command also rolls back; no false success.
        bridge.setPolicy(2)
        store.setEffectEnabled(false)
        precondition(store.bypass)
        await wait { !store.isBusy }
        precondition(!store.bypass && store.feedbackIsError && bridge.commandCount()==4)
        print("PASS: single-click disable and enable, delayed 500ms acknowledgement, stale refresh guard, timeout and command failure rollback")
    }
}
