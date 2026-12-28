// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import UniformTypeIdentifiers
import VisionKit

// VisionKit's highlights and hit tests use the image rectangle. Fit both
// views to that rectangle, including when a narrow crop follows a wide one.
@MainActor private final class Canvas: NSView {
    let image = NSImageView()
    let overlay = ImageAnalysisOverlayView(frame: .zero)

    override func layout() {
        super.layout()
        var area = bounds
        if let size = image.image?.size, size.width > 0, size.height > 0 {
            let scale = min(bounds.width / size.width, bounds.height / size.height)
            let w = size.width * scale, h = size.height * scale
            area = NSRect(x: (bounds.width - w) / 2, y: (bounds.height - h) / 2, width: w, height: h)
        }
        image.frame = area
        overlay.frame = area
        overlay.setContentsRectNeedsUpdate()
    }
}

@main @MainActor final class LiveTextViewer: NSObject, NSApplicationDelegate {
    private let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 780, height: 570),
                                  styleMask: [.titled, .closable, .miniaturizable, .resizable],
                                  backing: .buffered, defer: false)
    private let canvas = Canvas()
    private var image: NSImageView { canvas.image }
    private var overlay: ImageAnalysisOverlayView { canvas.overlay }
    private let status = NSTextField(wrappingLabelWithString: "打开一张图片，然后选取其中的文字。")
    private let openButton = NSButton(title: "打开图片…", target: nil, action: #selector(choose))
    private let copyButton = NSButton(title: "复制全文", target: nil, action: #selector(copyAll))
    private var pending: URL?
    private var busy = false

    static func main() {
        let app = NSApplication.shared
        let delegate = LiveTextViewer()
        app.delegate = delegate
        app.setActivationPolicy(.regular)
        withExtendedLifetime(delegate) { app.run() }
    }

    func applicationWillFinishLaunching(_ note: Notification) {
        let menu = NSMenu()
        func add(_ title: String, _ entries: [(String, Selector, String)]) {
            let items = NSMenu(title: title)
            for (name, action, key) in entries { items.addItem(withTitle: name, action: action, keyEquivalent: key) }
            menu.addItem(withTitle: title, action: nil, keyEquivalent: "").submenu = items
        }
        add("实况文本", [("退出实况文本", #selector(NSApplication.terminate(_:)), "q")])
        add("文件", [("打开图片…", #selector(choose), "o"), ("关闭", #selector(NSWindow.performClose(_:)), "w")])
        add("编辑", [("复制", #selector(NSText.copy(_:)), "c"), ("全选", #selector(NSText.selectAll(_:)), "a")])
        NSApp.mainMenu = menu
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        guard let content = window.contentView else { return }
        window.title = "实况文本"
        window.isReleasedWhenClosed = false
        window.contentMinSize = NSSize(width: 420, height: 320)
        openButton.target = self
        copyButton.target = self
        copyButton.isEnabled = false
        openButton.image = NSImage(systemSymbolName: "folder", accessibilityDescription: nil)
        copyButton.image = NSImage(systemSymbolName: "doc.on.doc", accessibilityDescription: nil)
        for button in [openButton, copyButton] { button.imagePosition = .imageLeading }
        status.alignment = .center
        status.textColor = .secondaryLabelColor
        status.font = .systemFont(ofSize: 15)
        image.imageScaling = .scaleProportionallyUpOrDown
        image.imageAlignment = .alignCenter
        overlay.preferredInteractionTypes = [.textSelection, .dataDetectors]
        canvas.addSubview(image)
        canvas.addSubview(overlay)
        overlay.trackingImageView = image
        for v in [openButton, copyButton, canvas, status] {
            v.translatesAutoresizingMaskIntoConstraints = false
            content.addSubview(v)
        }
        NSLayoutConstraint.activate([
            openButton.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 16),
            openButton.topAnchor.constraint(equalTo: content.topAnchor, constant: 14),
            copyButton.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -16),
            copyButton.centerYAnchor.constraint(equalTo: openButton.centerYAnchor),
            canvas.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 16),
            canvas.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -16),
            canvas.topAnchor.constraint(equalTo: openButton.bottomAnchor, constant: 14),
            canvas.bottomAnchor.constraint(equalTo: content.bottomAnchor, constant: -16),
            status.centerYAnchor.constraint(equalTo: canvas.centerYAnchor),
            status.centerXAnchor.constraint(equalTo: canvas.centerXAnchor),
            status.widthAnchor.constraint(lessThanOrEqualTo: canvas.widthAnchor, constant: -32)
        ])
        window.center()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        if let url = pending { pending = nil; show(url) }
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        guard let url = urls.first else { return }
        if !window.isVisible || busy { pending = url } else { show(url) }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    @objc private func choose() {
        guard !busy else { return }
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.image]
        panel.beginSheetModal(for: window) { [weak self] result in
            if result == .OK, let url = panel.url { self?.show(url) }
        }
    }

    @objc private func copyAll() {
        guard let text = overlay.analysis?.transcript, !text.isEmpty else { return }
        NSPasteboard.general.clearContents()
        if NSPasteboard.general.setString(text, forType: .string) { copyButton.title = "已复制" }
    }

    private func show(_ url: URL) {
        busy = true
        window.title = url.lastPathComponent
        copyButton.title = "复制全文"
        copyButton.isEnabled = false
        openButton.isEnabled = false
        image.image = nil
        overlay.analysis = nil
        status.isHidden = false
        status.stringValue = "正在识别文字…"
        Task {
            do {
                let (crop, analysis) = try await analyzeRegion(url)
                image.image = NSImage(cgImage: crop, size: .zero)
                canvas.needsLayout = true
                canvas.layoutSubtreeIfNeeded()
                overlay.analysis = analysis
                overlay.selectableItemsHighlighted = true
                status.isHidden = true
                copyButton.isEnabled = true
            } catch {
                status.stringValue = error.localizedDescription
            }
            busy = false
            openButton.isEnabled = true
            if let url = pending { pending = nil; show(url) }
        }
    }
}
