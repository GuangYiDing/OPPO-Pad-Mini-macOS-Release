// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import ApplicationServices
import Carbon.HIToolbox

private typealias TouchBarDestination = TouchBarTarget<SelectionFocus>

@MainActor
protocol TouchBarVideoController: AnyObject {
    var player: TouchBarVideo? { get }
    func start(onChange: @escaping (TouchBarVideo?) -> Void)
    func stop()
    func send(_ action: TouchBarAction, tappedAt: TimeInterval)
}

@MainActor
final class TouchBarContextKeys: DuoContextKeys {
    var onChange: (() -> Void)?
    var scene: DuoBarScene {
        let actions = target?.scene.actions(video: video?.player) ?? []
        return DuoBarScene(revision: revision, symbols: actions.map(\.symbolName))
    }

    private var revision: UInt64 = 0

    private let focus: DuoFocusMonitor
    private var target: TouchBarDestination?
    private let video: (any TouchBarVideoController)?
    private let modifiers: DuoModifierPanel

    init(focus: DuoFocusMonitor, modifiers: DuoModifierPanel, video: (any TouchBarVideoController)? = nil) {
        self.focus = focus
        self.modifiers = modifiers
        self.video = video
    }

    private static func destination(_ snapshot: DuoFocusSnapshot) -> TouchBarDestination? {
        let scene = TouchBarScene.resolve(bundleID: snapshot.app.bundleID, hasWindow: snapshot.selection.window != nil,
                                          role: snapshot.role, subrole: snapshot.subrole, editable: snapshot.editable,
                                          enabled: snapshot.enabled)
        guard scene != .unavailable else { return nil }
        return TouchBarDestination(pid: snapshot.app.pid, focus: snapshot.selection, scene: scene)
    }

    func stop() {
        video?.stop()
        revision &+= 1
        target = nil
    }

    func refresh() {
        stop()
        guard let snapshot = focus.snapshot, let destination = Self.destination(snapshot) else { return }
        target = destination
        guard destination.scene == .safari, video != nil else { return }
        let expected = focus.revision
        // The initial render can synchronously stop monitoring on a present failure.
        DispatchQueue.main.async { [weak self] in
            guard let self, self.focus.revision == expected, self.target == destination,
                  self.focus.confirmFrontApp(snapshot.app) else { return }
            self.video?.start { [weak self] _ in
                guard let self, self.focus.revision == expected, self.target == destination,
                      self.focus.confirmFrontApp(snapshot.app) else { return }
                self.revision &+= 1
                self.onChange?()
            }
        }
    }

    func perform(index: Int, revision: UInt64) {
        let tappedAt = ProcessInfo.processInfo.systemUptime
        guard let target, let action = target.action(at: index, revision: revision, currentRevision: self.revision,
                                                     video: video?.player) else { return }
        focus.revalidate { [weak self] snapshot in
            guard let self, target.allows(action, revision: revision, currentRevision: self.revision,
                                          current: Self.destination(snapshot), video: self.video?.player) else { return }
            self.send(action, pid: snapshot.app.pid, tappedAt: tappedAt)
        }
    }

    private func send(_ action: TouchBarAction, pid: pid_t, tappedAt: TimeInterval) {
        let key: Int
        switch action {
        case .back10, .play, .pause, .forward10:
            video?.send(action, tappedAt: tappedAt)
            return
        case .newFinderWindow: key = kVK_ANSI_N
        case .showDesktop, .missionControl:
            TouchBarContext.showWindows(desktop: action == .showDesktop)
            return
        case .back: key = kVK_ANSI_LeftBracket
        case .forward: key = kVK_ANSI_RightBracket
        case .newTab: key = kVK_ANSI_T
        case .enclosingFolder: key = kVK_UpArrow
        case .undo, .redo: key = kVK_ANSI_Z
        case .copy: key = kVK_ANSI_C
        case .paste: key = kVK_ANSI_V
        }
        let flags: CGEventFlags = action == .redo ? [.maskCommand, .maskShift] : .maskCommand
        KeySender.sendKey(CGKeyCode(key), flags: flags.union(modifiers.consume(for: pid)), targetPid: pid)
    }
}
