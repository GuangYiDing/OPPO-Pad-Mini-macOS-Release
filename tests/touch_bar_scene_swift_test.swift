// SPDX-License-Identifier: BSD-2-Clause-Patent

@main
struct TouchBarSceneTest {
    static func main() {
        let finder = "com.apple.finder"
        let safari = "com.apple.Safari"
        let editor = "com.apple.TextEdit"
        let desktop = TouchBarScene.resolve(bundleID: finder, hasWindow: false)
        let browser = TouchBarScene.resolve(bundleID: safari, hasWindow: true, role: "AXWebArea")
        let files = TouchBarScene.resolve(bundleID: finder, hasWindow: true, role: "AXOutline")
        let editing = TouchBarScene.resolve(bundleID: editor, hasWindow: true, role: "AXTextArea")
        let general = TouchBarScene.resolve(bundleID: "com.apple.Preview", hasWindow: true)
        precondition(desktop.actions == [.showDesktop, .missionControl, .newFinderWindow])
        precondition(browser.actions == [.back, .forward, .newTab])
        precondition(files.actions == [.back, .forward, .enclosingFolder])
        precondition(editing.actions == [.undo, .redo, .paste])
        precondition(general.actions == [.undo, .copy, .paste])
        let actions = Set([desktop, browser, files, editing, general].flatMap(\.actions))
        precondition(actions.count == 11 && actions.allSatisfy { !$0.symbolName.isEmpty })

        let playing = TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.playing.seek")!
        let paused = TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.paused.seek")!
        let live = TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.playing.fixed")!
        precondition(browser.actions(video: playing) == [.back10, .pause, .forward10])
        precondition(browser.actions(video: paused) == [.back10, .play, .forward10])
        precondition(browser.actions(video: live) == [.pause])
        precondition(browser.actions(video: nil) == browser.actions)
        precondition(editing.actions(video: playing) == editing.actions)
        precondition(TouchBarScene.unavailable.actions(video: playing).isEmpty)
        precondition(TouchBarVideo(payload: "invalid.playing.seek") == nil)
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.playing") == nil) // 2 segments
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.playing.seek.extra") == nil) // 4 segments
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.buffering.seek") == nil) // unknown state
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcdef.playing.live") == nil) // unknown mode
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcde.playing.seek") == nil) // 31 hex
        precondition(TouchBarVideo(payload: "0123456789abcdef0123456789abcdeff.playing.seek") == nil) // 33 hex
        precondition(TouchBarVideo(payload: "0123456789ABCDEF0123456789ABCDEF.playing.seek")?.id == "0123456789ABCDEF0123456789ABCDEF") // uppercase hex parses; ids are opaque
        let page = TouchBarTarget(pid: 81, focus: 6, scene: browser)
        // With no video provider the same slot remains a normal navigation key.
        precondition(page.action(at: 1, revision: 1, currentRevision: 1, video: nil) == .forward)
        precondition(page.action(at: 1, revision: 2, currentRevision: 2, video: playing) == .pause)
        precondition(page.action(at: 1, revision: 1, currentRevision: 2, video: playing) == nil)
        precondition(page.action(at: 1, revision: 2, currentRevision: 2, video: live) == nil)
        precondition(page.action(at: -1, revision: 2, currentRevision: 2, video: nil) == nil)
        precondition(page.allows(.pause, revision: 1, currentRevision: 1, current: page, video: playing))
        precondition(!page.allows(.pause, revision: 1, currentRevision: 2, current: page, video: playing))
        precondition(!page.allows(.forward10, revision: 1, currentRevision: 1, current: page, video: live))
        precondition(!page.allows(.pause, revision: 1, currentRevision: 1, current: page, video: paused))
        precondition(!page.allows(.back, revision: 1, currentRevision: 1, current: page, video: playing))

        precondition(TouchBarScene.resolve(bundleID: safari, hasWindow: true, role: "AXTextField") == editing)
        precondition(TouchBarScene.resolve(bundleID: finder, hasWindow: true, subrole: "AXSearchField") == editing)
        precondition(TouchBarScene.resolve(bundleID: safari, hasWindow: true, role: "AXGroup", editable: true) == editing)
        precondition(TouchBarScene.resolve(bundleID: editor, hasWindow: true, role: "AXTextArea", editable: false) == general)
        precondition(TouchBarScene.resolve(bundleID: editor, hasWindow: true, role: "AXTextField", enabled: false) == general)
        precondition(TouchBarScene.resolve(bundleID: editor, hasWindow: false) == general)
        precondition(TouchBarScene.resolve(bundleID: safari, hasWindow: true, role: "AXSecureTextField").actions.isEmpty)
        precondition(TouchBarScene.resolve(bundleID: finder, hasWindow: false, subrole: "AXSecureTextField").actions.isEmpty)
        precondition(TouchBarScene.resolve(bundleID: editor, hasWindow: true, role: "AXTextField", protected: true).actions.isEmpty)
        precondition(TouchBarScene.resolve(bundleID: "com.apple.loginwindow", hasWindow: true).actions.isEmpty)

        let emptyDesktop = TouchBarTarget(pid: 40, focus: 0, scene: desktop)
        let finderWindow = TouchBarTarget(pid: 40, focus: 1, scene: files)
        precondition(emptyDesktop.allows(.newFinderWindow, revision: 1, currentRevision: 1, current: emptyDesktop))
        precondition(!emptyDesktop.allows(.newFinderWindow, revision: 1, currentRevision: 1, current: finderWindow))

        // The finger went down in field 1. Field 2 has exactly the same three buttons.
        let pressed = TouchBarTarget(pid: 44, focus: 1, scene: editing)
        let otherField = TouchBarTarget(pid: 44, focus: 2, scene: editing)
        let otherApp = TouchBarTarget(pid: 45, focus: 1, scene: editing)
        precondition(pressed.allows(.paste, revision: 3, currentRevision: 3, current: pressed))
        precondition(!pressed.allows(.copy, revision: 3, currentRevision: 3, current: pressed))
        precondition(!pressed.allows(.paste, revision: 3, currentRevision: 4, current: pressed))
        precondition(!pressed.allows(.paste, revision: 3, currentRevision: 3, current: otherField))
        precondition(!pressed.allows(.paste, revision: 3, currentRevision: 3, current: otherApp))
        precondition(!pressed.allows(.paste, revision: 3, currentRevision: 3, current: nil))
        let readOnly = TouchBarTarget(pid: 44, focus: 1, scene: general)
        precondition(!pressed.allows(.paste, revision: 3, currentRevision: 3, current: readOnly))
        print("touch_bar_scene_swift_test PASS")
    }
}
