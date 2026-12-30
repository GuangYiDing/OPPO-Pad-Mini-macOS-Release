// SPDX-License-Identifier: BSD-2-Clause-Patent
import Combine
import Darwin
import Foundation

@MainActor
final class OPDPanelColour: ObservableObject {
    static let shared = OPDPanelColour()
    // The driver's neutral 6940 K is equivalent to the off switch.
    static let range = 2610...6930  // 10 K slider stops
    private static let activeRange = 2610...6939  // serial/sysctl resolution is 1 K
    private static let node = "kern.opd2515.colour"
    private static let saved = "panelColourKelvin"
    private static let restore = "panelColourEnabled"

    @Published private(set) var available = false
    @Published private(set) var enabled = false
    @Published private(set) var kelvin = 5100
    @Published private(set) var failed = false
    @Published private(set) var restoresAtLaunch = false
    private(set) var pending: Task<Void, Never>?
    private let defaults: UserDefaults
    private let read: () -> Int?
    private let write: (Int) -> Int32

    private convenience init() {
        self.init(defaults: .standard, read: {
            var k: Int32 = 0
            var size = MemoryLayout.size(ofValue: k)
            guard sysctlbyname(Self.node, &k, &size, nil, 0) == 0,
                  size == MemoryLayout<Int32>.size else { return nil }
            return Int(k)
        }, write: { k in
            var value = Int32(k)
            return sysctlbyname(Self.node, nil, nil, &value, MemoryLayout<Int32>.size) == 0 ? 0 : errno
        })
    }

    init(defaults: UserDefaults, read: @escaping () -> Int?, write: @escaping (Int) -> Int32) {
        self.defaults = defaults
        self.read = read
        self.write = write
        self.restoresAtLaunch = defaults.bool(forKey: Self.restore)
    }

    func start() {
        let last = defaults.integer(forKey: Self.saved)
        if Self.activeRange.contains(last) { kelvin = last }
        restoresAtLaunch = defaults.bool(forKey: Self.restore)
        refresh(clearStaleFailure: false)
        if available && restoresAtLaunch && Self.activeRange.contains(last) && !(enabled && kelvin == last) {
            set(last)
        }
    }

    func refresh() {
        refresh(clearStaleFailure: true)
    }

    private func refresh(clearStaleFailure: Bool) {
        guard pending == nil else { return }
        guard let current = read() else { available = false; return }
        let wasAvailable = available
        let oldEnabled = enabled
        let oldKelvin = kelvin
        available = true
        enabled = current != 0
        if enabled { kelvin = min(Self.activeRange.upperBound, max(Self.activeRange.lowerBound, current)) }
        if clearStaleFailure && failed && (!wasAvailable || enabled != oldEnabled || (enabled && kelvin != oldKelvin)) {
            failed = false
        }
    }

    // The panel can remain on after a failed off request. Cancelling the
    // saved launch preference must not depend on another hardware write.
    var canCancelRestore: Bool {
        (!enabled || failed) && pending == nil && restoresAtLaunch
    }

    private func setRestore(_ value: Bool) {
        defaults.set(value, forKey: Self.restore)
        restoresAtLaunch = value
    }

    func cancelRestore() {
        guard canCancelRestore else { return }
        setRestore(false)
        failed = false
    }

    // Coalesce slider samples. A switch action supersedes both previews and retries.
    func preview(_ k: Int) {
        guard enabled, available, Self.range.contains(k) else { return }
        kelvin = k
        guard pending == nil else { return }
        schedule(after: 50, retries: 3)
    }

    func set(_ k: Int) {
        guard available, k == 0 || Self.activeRange.contains(k) else { return }
        pending?.cancel()
        pending = nil
        enabled = k != 0
        if enabled { kelvin = k }
        apply(retries: 3)
    }

    private func schedule(after milliseconds: UInt64, retries: Int) {
        let target = kelvin
        pending = Task { [weak self] in
            do { try await Task.sleep(nanoseconds: milliseconds * 1_000_000) }
            catch { return }
            guard !Task.isCancelled, let self else { return }
            self.pending = nil
            // Keep the coalescing deadline, but a different value starts fresh.
            self.apply(retries: self.kelvin == target ? retries : 3)
        }
    }

    private func apply(retries: Int) {
        let result = write(enabled ? kelvin : 0)
        if result == EBUSY && retries > 0 {
            schedule(after: 200, retries: retries - 1)
            return
        }
        failed = result != 0
        if failed {
            let requestedOff = !enabled
            refresh(clearStaleFailure: false)
            // Cancelling a busy launch restore can leave the panel already off.
            // Only a successful readback of zero confirms that request.
            guard result == EBUSY, requestedOff, available, !enabled else { return }
            failed = false
        }
        if enabled { defaults.set(kelvin, forKey: Self.saved) }
        setRestore(enabled)
    }
}
