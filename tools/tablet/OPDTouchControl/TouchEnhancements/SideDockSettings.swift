// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import SwiftUI

extension DuoDesktopButton {
    private var presentation: (symbol: String, english: String, chinese: String) {
        switch self {
        case .keyboard: return ("keyboard", "Virtual Keyboard", "虚拟键盘")
        case .touchMode: return ("hand.point.up.left.fill", "Switch Touch Mode", "切换触控模式")
        case .layouts: return ("uiwindow.split.2x1", "Window Layout", "窗口排版")
        case .controlCenter: return ("slider.horizontal.3", "Control Center", "控制中心")
        case .notifications: return ("bell", "Notification Center", "通知中心")
        case .systemSettings: return ("gearshape", "System Settings", "系统设置")
        case .spotlight: return ("magnifyingglass", "Spotlight", "聚焦搜索")
        case .missionControl: return ("rectangle.3.group", "Mission Control", "调度中心")
        case .showDesktop: return ("desktopcomputer", "Show Desktop", "显示桌面")
        case .switchApp: return ("rectangle.on.rectangle", "Switch Apps", "切换应用")
        case .dock: return ("dock.rectangle", "Dock", "程序坞")
        case .menuBar: return ("menubar.rectangle", "Menu Bar", "菜单栏")
        case .previousSpace: return ("rectangle.lefthalf.inset.filled", "Previous Desktop", "上一个桌面")
        case .nextSpace: return ("rectangle.righthalf.inset.filled", "Next Desktop", "下一个桌面")
        case .modifiers: return ("command", "Modifiers", "修饰键面板")
        case .escape: return ("escape", "Esc", "Esc")
        case .tab: return ("arrow.right.to.line", "Tab", "Tab")
        case .enter: return ("return", "Return", "回车")
        case .backspace: return ("delete.left", "Backspace", "退格")
        case .space: return ("space", "Space", "空格")
        case .copy: return ("doc.on.doc", "Copy", "复制")
        case .paste: return ("doc.on.clipboard", "Paste", "粘贴")
        case .cut: return ("scissors", "Cut", "剪切")
        case .undo: return ("arrow.uturn.backward", "Undo", "撤销")
        case .redo: return ("arrow.uturn.forward", "Redo", "重做")
        case .selectAll: return ("selection.pin.in.out", "Select All", "全选")
        case .screenshot: return ("camera", "Capture Screen", "全屏截图")
        case .captureArea: return ("viewfinder", "Capture Selection", "区域截图")
        case .recordScreen: return ("record.circle", "Screen Recording", "录屏工具")
        case .playPause: return ("playpause.fill", "Play or Pause", "播放与暂停")
        case .previousTrack: return ("backward.end.fill", "Previous Track", "上一曲")
        case .nextTrack: return ("forward.end.fill", "Next Track", "下一曲")
        case .mute: return ("speaker.slash.fill", "Mute", "静音")
        case .volumeDown: return ("speaker.wave.1.fill", "Volume Down", "降低音量")
        case .volumeUp: return ("speaker.wave.3.fill", "Volume Up", "提高音量")
        case .brightnessDown: return ("sun.min.fill", "Brightness Down", "降低亮度")
        case .brightnessUp: return ("sun.max.fill", "Brightness Up", "提高亮度")
        case .rotationLock: return ("lock.rotation", "Rotation Lock", "旋转锁定")
        case .more: return ("ellipsis", "More", "更多")
        case .settings: return ("gearshape.fill", "Camera-Side Bar Settings", "侧边栏设置")
        }
    }

    var title: String { OPDL10n.s(en: presentation.english, zh: presentation.chinese) }
    var symbolName: String { presentation.symbol }
}

extension DuoButtonGroup {
    var title: String {
        switch self {
        case .upper: return OPDL10n.s(en: "Top Buttons", zh: "上方固定按钮")
        case .lower: return OPDL10n.s(en: "Bottom Buttons", zh: "底部固定按钮")
        case .menu: return OPDL10n.s(en: "More", zh: "更多")
        }
    }
}

struct OPDSideDockSettings: View {
    @ObservedObject var dock: OPDSideDockController
    @ObservedObject var layout: OPDWindowLayout
    @State private var editingGroup: DuoButtonGroup?

    var body: some View {
        Form {
            if !dock.retirementFailures.isEmpty {
                Section {
                    ForEach(dock.retirementFailures, id: \.self) { issue in
                        Text(OPDL10n.s(en: "Couldn’t stop \(issue.name) for this account. \(issue.reason)",
                                       zh: "未能在当前账户停用 \(issue.name)。\(issue.reason)"))
                    }
                    Button(OPDL10n.s(en: "Check Again", zh: "重新检查")) {
                        dock.retireLegacyAppsIfReady(retry: true)
                    }
                }
            }
            Section {
                let title = OPDL10n.s(en: "Enable Camera-Side Bar", zh: "启用摄像头侧边栏")
                if let status = dock.barStatus {
                    Toggle(title, isOn: Binding(
                        get: { status.enabled },
                        set: { enabled in
                            let deadline = ProcessInfo.processInfo.systemUptime + 25
                            dock.syncBarStatus(change: OPDDuoBarChange(enabled: enabled, slot: status.slot, deadline: deadline))
                        }
                    ))
                    .disabled(dock.barRequestPending || status.checkedWrites != true)
                } else {
                    Text(title)
                }
                if dock.barRequestPending {
                    ProgressView().controlSize(.small)
                }
                if let error = dock.barRequestError {
                    Text(error).foregroundStyle(.secondary)
                    Button(OPDL10n.s(en: "Reload Setting", zh: "重新读取设置")) { dock.syncBarStatus() }
                }
            } footer: {
                if let status = dock.barStatus {
                    let slot = status.slot == .next ? "Next" : "Stable"
                    if status.needsRestart {
                        Text(status.enabled
                             ? OPDL10n.s(en: "Restart into \(slot) to use the camera-side bar.",
                                         zh: "重启进入 \(slot) 后即可使用摄像头侧边栏。")
                             : OPDL10n.s(en: "Restart into \(slot) to use the full display.",
                                         zh: "重启进入 \(slot) 后，主画面将铺满整个屏幕。"))
                    } else {
                        Text(status.enabled
                             ? OPDL10n.s(en: "Turn off and restart to use the full display in \(slot).",
                                         zh: "仅修改当前启动项 \(slot)。关闭后重启即可使用完整屏幕。")
                             : OPDL10n.s(en: "\(slot) uses the full display. Turn on and restart to reserve space for the bar.",
                                         zh: "当前启动项 \(slot) 使用完整屏幕。开启后重启即可为侧边栏预留空间。"))
                    }
                }
            }
            if dock.barStatus?.enabled != false {
                barOptions
            }
        }
        .formStyle(.grouped)
        .onAppear { dock.syncBarStatus() }
        .sheet(item: $editingGroup) { group in
            OPDShortcutOrderView(dock: dock, group: group)
        }
    }

    private var barOptions: some View {
        Group {
            Section {
                Toggle(OPDL10n.s(en: "Show on Desktop", zh: "桌面显示侧边栏"), isOn: $dock.desktopEnabled)
                Toggle(OPDL10n.s(en: "Show in Full Screen", zh: "全屏显示侧边栏"), isOn: $dock.isEnabled)
                Toggle(OPDL10n.s(en: "Show on Lock Screen", zh: "锁屏显示侧边栏"), isOn: $dock.lockScreenEnabled)
                if dock.desktopEnabled {
                    Toggle(OPDL10n.s(en: "Auto-Hide Top Menu Bar in Landscape", zh: "横屏时自动隐藏顶部菜单栏"), isOn: $dock.autoHideMenuBarInLandscape)
                }
                if !layout.trusted && (dock.isEnabled || dock.desktopEnabled) {
                    Button(OPDL10n.s(en: "Allow Accessibility for Window Layout and Menus…",
                                     zh: "为窗口排版和菜单按钮开启辅助功能权限…")) {
                        OPDTouchSession.requestAccessibility()
                    }
                }
            } footer: {
                Text(OPDL10n.s(en: "Renders a pure-black status and shortcut bar directly in the hardware-reserved camera-side strip. On the native lock screen it shows status indicators and the keyboard button, replacing the floating left toggle.",
                               zh: "在硬件预留的摄像头一侧直接渲染纯黑状态与快捷侧边栏，不占用也不会遮挡主屏幕窗口。原生锁屏下会以安全模式仅显示状态与键盘按钮，并代替左侧悬浮键盘按钮。"))
            }

            Section {
                ForEach(DuoButtonGroup.allCases) { group in
                    let items = dock.desktopRail.items(group)
                    Button { editingGroup = group } label: {
                        HStack(spacing: 10) {
                            Text(group.title)
                            Spacer()
                            ForEach(items, id: \.self) { item in
                                Image(systemName: item.symbolName).help(item.title)
                            }
                            Text("\(items.count)/\(group.limit)").monospacedDigit()
                            Image(systemName: "chevron.right").font(.caption)
                        }
                        .contentShape(Rectangle())
                    }
                    .buttonStyle(.plain)
                }
            } footer: {
                Text(OPDL10n.s(en: "Hold Esc to show the desktop or hold the keyboard for modifiers. The middle buttons follow the current app.",
                               zh: "长按 Esc 显示桌面，长按键盘打开修饰键面板。中间的动态按钮跟随当前应用切换。"))
            }

            if dock.barStatus?.enabled == true {
                SafariVideoSettings()
            }

            Section {
                Toggle(OPDL10n.s(en: "Time", zh: "时间"), isOn: $dock.indicators.clock)
                Toggle("Wi-Fi", isOn: $dock.indicators.wifi)
                Toggle(OPDL10n.s(en: "Battery", zh: "电量"), isOn: $dock.indicators.battery)
            } header: {
                Text(OPDL10n.s(en: "Status Indicators", zh: "状态指示显示"))
            } footer: {
                Text(OPDL10n.s(en: "Shown on the camera-side bar across desktop, full screen, and lock screen.",
                               zh: "在桌面、全屏与锁屏模式下均显示在摄像头侧边栏顶部。"))
            }
            if dock.desktopEnabled || dock.isEnabled {
                Section {
                    Toggle(OPDL10n.s(en: "Hide Duplicate Menu Bar Icons", zh: "隐藏重复的菜单栏图标"),
                           isOn: $dock.hideDuplicates)
                } footer: {
                    Text(OPDL10n.s(en: "The keyboard icon hides when its shortcut is shown on the bar. The main icon hides only when both Touch Mode and Control Center are on the bar and menu bar metrics are off.",
                                   zh: "侧边栏包含键盘按钮时隐藏顶部键盘图标；同时包含触控模式和控制中心按钮，且菜单栏硬件指标已关闭时，才隐藏主图标。"))
                }
            }
            if dock.desktopEnabled || dock.isEnabled || dock.lockScreenEnabled {
                Section {
                    Toggle(OPDL10n.s(en: "OLED Pixel Shift", zh: "防烧屏像素微移"), isOn: $dock.burnInShiftEnabled)
                    Toggle(OPDL10n.s(en: "Dim When Idle", zh: "静置后降低图标亮度"), isOn: $dock.autoDimEnabled)
                } header: {
                    Text(OPDL10n.s(en: "OLED Burn-in Protection", zh: "OLED 防烧屏"))
                } footer: {
                    Text(OPDL10n.s(en: "Subtly shifts status icons and buttons by 1 px per minute within safe margins to reduce OLED burn-in without entering the camera keep-out.",
                                   zh: "每分钟自动微移 1 像素，在安全范围内分散 OLED 像素损耗且不会侵入摄像头区域；配合静置降亮可进一步减少残影。"))
                }
            }
        }
    }
}

private struct OPDShortcutOrderView: View {
    @ObservedObject var dock: OPDSideDockController
    let group: DuoButtonGroup
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        let buttons = dock.desktopRail.items(group)
        VStack(spacing: 12) {
            HStack {
                Text(group.title).font(.headline)
                Text("\(buttons.count)/\(group.limit)").foregroundStyle(.secondary)
                Spacer()
                Button(OPDL10n.s(en: "Done", zh: "完成")) { dismiss() }
                    .keyboardShortcut(.defaultAction)
            }
            List {
                Section(OPDL10n.s(en: "Selected · drag to reorder", zh: "已选 · 拖动排序")) {
                    ForEach(buttons, id: \.self) { button in
                        row(button, selected: true)
                    }
                    .onMove { source, destination in
                        guard let index = source.first, buttons.indices.contains(index) else { return }
                        let target = destination > index ? destination - 1 : destination
                        guard buttons.indices.contains(target) else { return }
                        dock.desktopRail.move(buttons[index], to: buttons[target], in: group)
                    }
                }
                Section(OPDL10n.s(en: "Available", zh: "可选操作")) {
                    ForEach(DuoDesktopButton.builtins.filter { !dock.desktopRail.contains($0) }, id: \.self) { item in
                        row(item, selected: false).disabled(buttons.count >= group.limit)
                    }
                }
            }
            Text(OPDL10n.s(en: "To move a button between groups, deselect it in its current group first.",
                           zh: "要跨区移动按钮，先在原分区取消勾选。"))
                .font(.footnote).foregroundStyle(.secondary)
        }
        .padding(20)
        .frame(width: 420, height: 480)
    }

    private func row(_ item: DuoDesktopButton, selected: Bool) -> some View {
        HStack {
            Toggle(isOn: Binding(get: { selected }, set: { dock.desktopRail.setPinned(item, $0, in: group) })) {
                Label(item.title, systemImage: item.symbolName)
            }
            .toggleStyle(.checkbox)
            Spacer()
            if selected { Image(systemName: "line.3.horizontal").foregroundStyle(.secondary) }
        }
        .frame(minHeight: 36)
    }
}
