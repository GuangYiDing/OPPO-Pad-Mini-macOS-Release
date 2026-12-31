// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import SwiftUI

func lightText(_ value: Int32) -> String {
    if value < 0 { return "—" }
    if value < 10_000 { return String(format: "%.1f", Double(value) / 1000) }
    return String((value + 500) / 1000)
}

@MainActor
final class PanelModel: ObservableObject {
    @Published private(set) var state: BrightnessState?
    @Published private(set) var notice: String?
    @Published private(set) var warning = false
    @Published private(set) var monitoring = false
    var flash: ((String, Bool) -> Void)?
    private let session = BrightnessSession()
    private let native = NativeBrightnessMonitor()
    private var pending: Task<Void, Never>?
    private var polling: Timer?
    private var restoreFailed = false
    private var readiness: Task<Void, Never>?

    func launch() {
        if (try? session.read()) != nil {
            attach()
            return
        }
        // launchd can run before the new service is visible. Retry read-only
        // discovery; never repeat a profile write merely because it failed.
        refresh()
        readiness = Task { @MainActor [weak self] in
            for seconds: UInt64 in [1, 2, 4, 8] {
                do { try await Task.sleep(nanoseconds: seconds * 1_000_000_000) } catch { return }
                guard let self else { return }
                if (try? self.session.read()) != nil {
                    self.warning = false
                    self.notice = nil
                    self.attach()
                    return
                }
            }
        }
    }

    private func attach() {
        do {
            state = try session.restore()
        } catch {
            restoreFailed = true
            report(error)
            refresh()
        }
        if state != nil {
            monitoring = native.start(restored: !restoreFailed, onCommit: { [weak self] candidate in
                self?.nativeRelease(candidate)
             })
        }
    }

    func stop() {
        readiness?.cancel()
        pending?.cancel()
        polling?.invalidate()
        native.stop()
    }

    func visible(_ shown: Bool) {
        polling?.invalidate()
        polling = nil
        guard shown else { return }
        refresh()
        let timer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in self?.refresh() }
        }
        timer.tolerance = 0.18
        polling = timer
    }

    // Telemetry refreshes are read-only, including after a wake or a change by OPDTouchControl.
    private func refresh() {
        do {
            let live = try session.read()
            if state != live { state = live }
        } catch {
            state = nil
            report(error)
        }
    }

    private func report(_ error: Error) {
        warning = true
        notice = error.localizedDescription
    }

    func toggle(_ enabled: Bool) {
        cancelPending()
        do {
            let before = try session.read()
            if before.enabled != enabled { try session.driver.switchALS(enabled) }
            state = try session.read()
            guard state?.enabled == enabled else { throw BrightnessError.notReady }
            if !restoreFailed { notice = nil; warning = false }
        } catch { report(error) }
    }

    private func nativeRelease(_ start: BrightnessState) {
        pending?.cancel()
        guard !restoreFailed, start.enabled, start.canRemember else {
            native.result(saved: false)
            return
        }
        let epoch = native.epoch
        pending = Task { @MainActor [weak self] in
            var check = ReleaseCheck(start: start)
            while !Task.isCancelled {
                do { try await Task.sleep(nanoseconds: 120_000_000) } catch { return }
                guard let self, !Task.isCancelled else { return }
                guard self.native.epoch == epoch, let live = try? self.session.read() else {
                    self.native.result(saved: false, unstable: true)
                    return
                }
                switch check.observe(live) {
                case .wait: continue
                case .cancel: self.native.result(saved: false, unstable: true); return
                case .save:
                    guard self.native.canCommit else {
                        self.native.result(saved: false, unstable: true)
                        return
                    }
                    self.commit(.current, matching: check)
                    return
                }
            }
        }
    }

    func cancelPending() {
        pending?.cancel()
        native.discardGesture()
    }
    func saveCurrent() {
        cancelPending()
        commit(.current)
    }
    func clear() {
        cancelPending()
        commit(.clear)
    }
    private func commit(_ command: ProfileCommand, matching check: ReleaseCheck? = nil) {
        let automatic = check != nil
        do {
            let result = try session.remember(command, matching: check)
            if automatic { native.result(saved: true) }
            state = result
            restoreFailed = false
            warning = false
            if case .clear = command {
                notice = "已恢复默认曲线，自动亮度开关保持不变。"
            } else {
                notice = "已记住当前光线下的亮度。"
                flash?("已记住", true)
            }
        } catch {
            report(error)
            if automatic { native.result(saved: false); flash?("未记住", false) }
        }
    }
}

struct LightPanel: View {
    @ObservedObject var model: PanelModel
    @State private var clearing = false
    @State private var listing = false
    private var state: BrightnessState? { model.state }
    private var points: [BrightnessPoint] { state?.profile.points ?? [] }
    private var cap: BrightnessPoint? {
        guard let state else { return nil }
        return state.profile.cap(at: state.mlux)
    }
    private var hint: String {
        if state == nil { return "暂时无法读取内置屏幕的光感与亮度。" }
        if state?.enabled == false { return "自动亮度已关闭。仍可手动保存，开启后生效。" }
        if !model.monitoring { return "未连接控制中心。调整后请点「记住当前亮度」。" }
        return "在控制中心缓慢拖动亮度滑块，松手后停一秒。菜单栏显示「已记住」即保存成功。"
    }
    var body: some View {
        VStack(alignment: .leading, spacing: 17) {
            HStack(spacing: 12) {
                Image(systemName: "sun.max.fill")
                    .font(.system(size: 25, weight: .semibold)).foregroundStyle(.orange)
                    .frame(width: 46, height: 46)
                    .background(.orange.opacity(0.14), in: RoundedRectangle(cornerRadius: 15))
                VStack(alignment: .leading, spacing: 4) {
                    Text("亮度记忆").font(.system(size: 22, weight: .semibold))
                    Text("记住你在不同光线下偏好的亮度。").font(.callout).foregroundStyle(.secondary)
                }
                Spacer()
                Button { NSApp.terminate(nil) } label: {
                    Image(systemName: "power").frame(width: 30, height: 32)
                }.help("退出亮度记忆").accessibilityLabel("退出亮度记忆")
                Button { listing = true } label: {
                    HStack(spacing: 4) {
                        Text("\(points.count) / 8").monospacedDigit()
                        Image(systemName: "chevron.right").font(.caption)
                    }.padding(.horizontal, 3).frame(height: 32)
                }.disabled(points.isEmpty).accessibilityLabel("查看已保存的 \(points.count) 条记忆")
            }
            VStack(spacing: 15) {
                HStack(spacing: 18) {
                    metric("屏幕亮度", state.map { $0.dbv >= 175 ? String($0.percent) : "—" } ?? "—", "%")
                    Divider().frame(height: 48)
                    metric("环境光", lightText(state?.mlux ?? -1), "lx")
                }
                Divider()
                HStack {
                    Label("附近记忆点上限", systemImage: "moon.stars")
                    Spacer()
                    Text(cap.map { "\($0.percent)%" } ?? "未设置")
                        .font(.system(size: 16, weight: .medium)).monospacedDigit()
                }
            }
            .padding(.horizontal, 20).padding(.vertical, 17)
            .background(.background, in: RoundedRectangle(cornerRadius: 19))
            .overlay(RoundedRectangle(cornerRadius: 19).stroke(.secondary.opacity(0.14)))
            VStack(alignment: .leading, spacing: 7) {
                Toggle("自动亮度", isOn: Binding(get: { state?.enabled == true }, set: model.toggle))
                    .font(.system(size: 16, weight: .semibold))
                    .toggleStyle(.switch).controlSize(.large).disabled(state == nil)
                    .frame(minHeight: 36)
                Text(hint).font(.system(size: 14)).foregroundStyle(.secondary)
                    .lineSpacing(3).fixedSize(horizontal: false, vertical: true)
            }
            Text(model.notice ?? "环境更暗时，屏幕仍可自动调低亮度。")
                .font(.system(size: 13, weight: .medium))
                .foregroundStyle(model.warning ? Color.orange : .secondary)
                .lineLimit(2).fixedSize(horizontal: false, vertical: true)
            Spacer(minLength: 0)
            HStack(spacing: 12) {
                Button { model.cancelPending(); clearing = true } label: {
                    Text("恢复默认").frame(maxWidth: .infinity, minHeight: 35)
                }.disabled(state == nil || (points.isEmpty && !model.warning))
                Button(action: model.saveCurrent) {
                    Label("记住当前亮度", systemImage: "checkmark.circle")
                        .frame(maxWidth: .infinity, minHeight: 35)
                }
                .buttonStyle(.borderedProminent).disabled(state?.canRemember != true)
            }.controlSize(.large)
        }
        .padding(22)
        .frame(width: 430, height: 476, alignment: .topLeading)
        .alert("恢复默认亮度曲线？", isPresented: $clearing) {
            Button("取消", role: .cancel) {}
            Button("清空记忆", role: .destructive, action: model.clear)
        } message: { Text("将清空所有已记住的光线和亮度，保留自动亮度开关当前的状态。") }
        .sheet(isPresented: $listing) { listView }
    }

    private func metric(_ name: String, _ value: String, _ unit: String) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            Text(name).font(.system(size: 14)).foregroundStyle(.secondary)
            HStack(alignment: .firstTextBaseline, spacing: 5) {
                Text(value).font(.system(size: 36, weight: .medium, design: .rounded))
                    .lineLimit(1).minimumScaleFactor(0.66).monospacedDigit()
                Text(unit).font(.system(size: 17)).foregroundStyle(.secondary)
            }
        }.frame(maxWidth: .infinity, alignment: .leading)
    }

    private var listView: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                Text("已记住的亮度").font(.title2.bold())
                Spacer()
                Button("完成") { listing = false }.controlSize(.large)
            }
            Text("相近光线会更新已有记忆。亮处设的低上限也会限制较暗环境的亮度。")
                .foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            ScrollView {
                VStack(spacing: 0) {
                    ForEach(points, id: \.mlux) { point in
                        HStack(spacing: 8) {
                            Image(systemName: point == cap ? "checkmark.circle.fill" : "circle")
                                .foregroundStyle(point == cap ? Color.accentColor : Color.secondary)
                            Text("\(lightText(point.mlux)) lx")
                            Spacer()
                            Text("上限 \(point.percent)%").fontWeight(.medium)
                        }.font(.system(size: 15)).monospacedDigit().frame(height: 41)
                        Divider()
                    }
                }
            }
        }.padding(21).frame(width: 372, height: 380)
    }
}

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate {
    private let model = PanelModel()
    private var status: NSStatusItem!
    private var window: NSWindow?
    private var resetIcon: Task<Void, Never>?
    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.accessory)
        status = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        status.button?.target = self
        status.button?.action = #selector(clicked)
        status.button?.sendAction(on: [.leftMouseUp, .rightMouseUp])
        status.button?.toolTip = "亮度记忆"
        icon()
        model.flash = { [weak self] message, ok in self?.flash(message, ok) }
        model.launch()
        if !CommandLine.arguments.contains("--login") { present() }
    }
    private func icon(_ system: String = "sun.max", _ text: String = "") {
        let image = NSImage(systemSymbolName: system, accessibilityDescription: "亮度记忆")
        image?.isTemplate = true
        status.button?.image = image
        status.button?.imagePosition = .imageLeading
        status.button?.title = text.isEmpty ? "" : " " + text
    }
    private func flash(_ title: String, _ ok: Bool) {
        resetIcon?.cancel()
        icon(ok ? "checkmark.circle.fill" : "exclamationmark.triangle", title)
        resetIcon = Task { @MainActor [weak self] in
            do { try await Task.sleep(nanoseconds: 2_700_000_000) } catch { return }
            self?.icon()
        }
    }
    @objc private func clicked() {
        if NSApp.currentEvent?.type == .rightMouseUp, let button = status.button {
            let menu = NSMenu()
            let open = menu.addItem(withTitle: "打开亮度记忆", action: #selector(present), keyEquivalent: "")
            open.target = self
            menu.addItem(.separator())
            menu.addItem(withTitle: "退出亮度记忆", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
            menu.popUp(positioning: nil, at: NSPoint(x: 0, y: button.bounds.height), in: button)
        } else { present() }
    }
    @objc private func present() {
        if window == nil {
            let host = NSHostingController(rootView: LightPanel(model: model))
            let panel = NSWindow(contentViewController: host)
            panel.title = "亮度记忆"
            panel.styleMask = [.titled, .closable, .miniaturizable]
            panel.isReleasedWhenClosed = false
            panel.delegate = self
            panel.setContentSize(NSSize(width: 430, height: 476))
            panel.center()
            window = panel
        }
        model.visible(true)
        NSApp.activate()
        window?.deminiaturize(nil)
        window?.makeKeyAndOrderFront(nil)
    }
    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        present()
        return true
    }
    func windowWillClose(_ notification: Notification) { model.visible(false) }
    func windowDidMiniaturize(_ notification: Notification) { model.visible(false) }
    func windowDidDeminiaturize(_ notification: Notification) { model.visible(true) }
    func applicationWillTerminate(_ notification: Notification) { model.stop() }
}
