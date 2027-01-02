// SPDX-License-Identifier: BSD-2-Clause-Patent

enum TouchBarAction: String, Equatable, Hashable, Sendable {
    case showDesktop, missionControl, newFinderWindow
    case back, forward, newTab, enclosingFolder
    case undo, redo, copy, paste
    case back10, play, pause, forward10

    var symbolName: String {
        switch self {
        case .showDesktop: return "desktopcomputer"
        case .missionControl: return "rectangle.3.group"
        case .newFinderWindow: return "macwindow.badge.plus"
        case .back: return "chevron.left"
        case .forward: return "chevron.right"
        case .newTab: return "plus.square"
        case .enclosingFolder: return "arrow.up"
        case .undo: return "arrow.uturn.backward"
        case .redo: return "arrow.uturn.forward"
        case .copy: return "doc.on.doc"
        case .paste: return "doc.on.clipboard"
        case .back10: return "gobackward.10"
        case .play: return "play.fill"
        case .pause: return "pause.fill"
        case .forward10: return "goforward.10"
        }
    }
}

struct TouchBarVideo: Equatable, Sendable {
    let id: String
    let paused: Bool
    let canSeek: Bool

    init?(payload: Substring) {
        let fields = payload.split(separator: ".", omittingEmptySubsequences: false)
        guard fields.count == 3, fields[0].count == 32, fields[0].allSatisfy(\.isHexDigit),
              fields[1] == "paused" || fields[1] == "playing",
              fields[2] == "seek" || fields[2] == "fixed" else { return nil }
        id = String(fields[0])
        paused = fields[1] == "paused"
        canSeek = fields[2] == "seek"
    }
}

enum TouchBarScene: Equatable, Sendable {
    case desktop, safari, finder, editing, general, unavailable

    func actions(video: TouchBarVideo?) -> [TouchBarAction] {
        guard self == .safari, let video else { return actions }
        let toggle: TouchBarAction = video.paused ? .play : .pause
        return video.canSeek ? [.back10, toggle, .forward10] : [toggle]
    }

    var actions: [TouchBarAction] {
        switch self {
        case .desktop: return [.showDesktop, .missionControl, .newFinderWindow]
        case .safari: return [.back, .forward, .newTab]
        case .finder: return [.back, .forward, .enclosingFolder]
        case .editing: return [.undo, .redo, .paste]
        case .general: return [.undo, .copy, .paste]
        case .unavailable: return []
        }
    }

    static func resolve(bundleID: String, hasWindow: Bool, role: String? = nil, subrole: String? = nil,
                        editable: Bool? = nil, enabled: Bool? = nil, protected: Bool = false) -> Self {
        guard !protected, role != "AXSecureTextField", subrole != "AXSecureTextField",
              bundleID != "com.apple.loginwindow", bundleID != "com.apple.SecurityAgent" else {
            return .unavailable
        }

        // Address/search fields and inline renames take precedence over app navigation.
        let textRole = ["AXTextField", "AXTextArea", "AXComboBox", "AXSearchField"].contains(role ?? "")
        if enabled != false && (editable ?? (textRole || subrole == "AXSearchField")) { return .editing }
        switch bundleID {
        case "com.apple.finder": return hasWindow ? .finder : .desktop
        case "com.apple.Safari": return .safari
        default: return .general
        }
    }
}

/// The AX window and focused element together identify a destination, even if its buttons match.
struct TouchBarTarget<Focus: Equatable>: Equatable {
    let pid: Int32
    let focus: Focus
    let scene: TouchBarScene

    func action(at index: Int, revision: UInt64, currentRevision: UInt64, video: TouchBarVideo?) -> TouchBarAction? {
        let actions = scene.actions(video: video)
        guard revision == currentRevision, actions.indices.contains(index) else { return nil }
        return actions[index]
    }

    func allows(_ action: TouchBarAction, revision: UInt64, currentRevision: UInt64, current: Self?,
                video: TouchBarVideo? = nil) -> Bool {
        revision == currentRevision && current == self && scene.actions(video: video).contains(action)
    }
}
