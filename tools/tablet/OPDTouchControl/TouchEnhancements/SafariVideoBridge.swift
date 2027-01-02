// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Foundation

/// Ask only the front Safari document over Apple Events (`do JavaScript`).
/// Query and action round trips run AppleScript strictly off the main thread;
/// results come back to the main actor. The probe returns media state only.
@MainActor
final class SafariVideoBridge: TouchBarVideoController {
    private var started = false
    private var inFlight: SafariVideoRequest?
    private var needsFreshQuery = false
    private var actions = SafariVideoActions()
    private var refresh: DispatchWorkItem?
    private var timeout: DispatchWorkItem?
    private var backoff: Int = 0
    private var onChange: ((TouchBarVideo?) -> Void)?
    private(set) var player: TouchBarVideo?

    static func safariURL() -> URL? {
        NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.apple.Safari")
    }

    static func enableScripting(completion: @escaping (Bool) -> Void) {
        DispatchQueue.global(qos: .userInitiated).async {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: "/usr/bin/defaults")
            process.arguments = ["write", "com.apple.Safari", "AllowJavaScriptFromAppleEvents", "-bool", "true"]
            do {
                try process.run()
                process.waitUntilExit()
                let success = process.terminationStatus == 0
                DispatchQueue.main.async { completion(success) }
            } catch {
                DispatchQueue.main.async { completion(false) }
            }
        }
    }

    static func checkScripting(completion: @escaping (SafariVideoProbe.ProbeError?) -> Void) {
        let source = SafariVideoProbe.appleScriptSource(query: SafariVideoProbe.permissionJavaScript())
        SafariVideoProbe.scriptQueue.async {
            let result = SafariVideoProbe.execute(source)
            DispatchQueue.main.async {
                if let error = result.error { completion(error) }
                else if result.reply == "none" { completion(.noDocument) }
                else { completion(result.reply == "1" ? nil : .scriptingDisabled) }
            }
        }
    }

    isolated deinit { stop() }

    func start(onChange: @escaping (TouchBarVideo?) -> Void) {
        self.onChange = onChange
        started = true
        needsFreshQuery = true
        query()
    }

    func stop() {
        started = false
        needsFreshQuery = false
        inFlight?.cancel()
        actions.clear()
        refresh?.cancel()
        refresh = nil
        timeout?.cancel()
        timeout = nil
        player = nil
        onChange = nil
        backoff = 0
    }

    func send(_ action: TouchBarAction, tappedAt: TimeInterval) {
        guard started, let player else { return }
        actions.append(action, id: player.id, now: tappedAt)
        if inFlight == nil { runNext(id: player.id) }
    }

    private func runNext(id: String) {
        let now = ProcessInfo.processInfo.systemUptime
        guard let pending = actions.next(id: id, now: now) else { return }
        runAction(pending.action, id: id, lifetime: pending.deadline - now)
    }

    private func runAction(_ action: TouchBarAction, id: String, lifetime: TimeInterval) {
        guard lifetime > 0 else { return }
        let expiry = Date().timeIntervalSince1970 + lifetime
        run(SafariVideoProbe.javaScript(action: action, id: id, expiresAt: expiry), isAction: true, lifetime: lifetime)
    }

    private func run(_ js: String, isAction: Bool, lifetime: TimeInterval = 1.5) {
        guard started, inFlight == nil else { return }
        needsFreshQuery = false
        refresh?.cancel()
        let request = SafariVideoRequest(lifetime: lifetime)
        inFlight = request
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.inFlight === request else { return }
            request.cancel()
            self.actions.clear()
            self.finish(nil)
        }
        timeout = work
        DispatchQueue.main.asyncAfter(deadline: .now() + lifetime, execute: work)
        let source = SafariVideoProbe.appleScriptSource(query: js, requireForeground: true)
        SafariVideoProbe.scriptQueue.async { [weak self] in
            let result = request.isCurrent() ? SafariVideoProbe.execute(source) : nil
            DispatchQueue.main.async { [weak self] in
                guard let self, self.inFlight === request else { return }
                self.inFlight = nil
                self.timeout?.cancel()
                self.timeout = nil
                guard self.started else { return }
                guard let result, request.isCurrent() else {
                    self.actions.clear()
                    if self.needsFreshQuery {
                        self.query()
                    } else {
                        self.finish(nil)
                    }
                    return
                }
                self.needsFreshQuery = false
                if result.error == .permissionDenied {
                    let notify = self.onChange
                    self.stop()
                    notify?(nil)
                    return
                }
                self.finish(result.reply)
                if isAction { self.scheduleQuery(after: 0.2) }
                if let player = self.player { self.runNext(id: player.id) }
                else { self.actions.clear() }
            }
        }
    }

    private func scheduleQuery(after delay: TimeInterval) {
        guard started else { return }
        refresh?.cancel()
        let work = DispatchWorkItem { [weak self] in self?.query() }
        refresh = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private func query() {
        run(SafariVideoProbe.javaScript(), isAction: false)
    }

    private func finish(_ raw: String?) {
        let next: TouchBarVideo? = raw.flatMap { SafariVideoProbe.parse(reply: $0) }.flatMap { video in
            TouchBarVideo(payload: Substring(SafariVideoProbe.payload(for: video)))
        }
        if player != next {
            player = next
            onChange?(next)
        }
        // Keep the state fresh while a video is live; back off when it is not.
        backoff = next != nil ? 0 : min(backoff + 1, 4)
        let delay = TimeInterval([0.5, 1, 2, 4, 4][backoff])
        if started { scheduleQuery(after: next != nil ? 2 : delay) }
    }
}
