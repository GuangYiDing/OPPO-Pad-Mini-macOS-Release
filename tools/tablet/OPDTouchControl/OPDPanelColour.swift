// SPDX-License-Identifier: BSD-2-Clause-Patent
import Combine
import Darwin
import Foundation

@MainActor
final class OPDPanelColour: ObservableObject {
    static let shared = OPDPanelColour()
    // The driver's neutral 6940 K is equivalent to the off switch.
    static let range = 2610...6930
    private static let node = "kern.opd2515.colour"
    private static let saved = "panelColourKelvin"
    private static let restore = "panelColourEnabled"

    @Published private(set) var available = false
    @Published private(set) var enabled = false
    @Published private(set) var kelvin = 5100
    @Published private(set) var failed = false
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
    }

    func start() {
        let last = defaults.integer(forKey: Self.saved)
        if Self.range.contains(last) { kelvin = last }
        refresh()
        if available && defaults.bool(forKey: Self.restore) && Self.range.contains(last) {
            set(last)
        }
    }

    func refresh() {
        guard pending == nil else { return }
        guard let current = read() else { available = false; return }
        available = true
        enabled = current != 0
        if enabled { kelvin = min(Self.range.upperBound, max(Self.range.lowerBound, current)) }
    }

    // Coalesce slider samples. A switch action supersedes both previews and retries.
    func preview(_ k: Int) {
        guard enabled, available, Self.range.contains(k) else { return }
        kelvin = k
        guard pending == nil else { return }
        schedule(after: 50, retries: 3)
    }

    func set(_ k: Int) {
        guard available, k == 0 || Self.range.contains(k) else { return }
        pending?.cancel()
        pending = nil
        enabled = k != 0
        if enabled { kelvin = k }
        else { defaults.set(false, forKey: Self.restore) }
        apply(retries: 3)
    }

    private func schedule(after milliseconds: UInt64, retries: Int) {
        pending = Task { [weak self] in
            do { try await Task.sleep(nanoseconds: milliseconds * 1_000_000) }
            catch { return }
            guard !Task.isCancelled else { return }
            self?.pending = nil
            self?.apply(retries: retries)
        }
    }

    private func apply(retries: Int) {
        let result = write(enabled ? kelvin : 0)
        if result == EBUSY && retries > 0 {
            schedule(after: 200, retries: retries - 1)
            return
        }
        failed = result != 0
        if failed { refresh(); return }
        if enabled { defaults.set(kelvin, forKey: Self.saved) }
        defaults.set(enabled, forKey: Self.restore)
    }
}
