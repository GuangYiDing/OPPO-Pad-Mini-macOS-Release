// SPDX-License-Identifier: BSD-2-Clause-Patent
// Airplane mode: section "飞行模式" of the page "性能与硬件", and its switch in the menu bar panel.
//
// macOS has no such mode on a Mac. This one turns off what the user could turn off by hand: Wi-Fi by CoreWLAN, Bluetooth by IOBluetooth. What was on
// before and what comes next is decided in OPDAirplane.h.

import CoreBluetooth
import CoreWLAN
import Darwin
import Foundation
import SwiftUI

// MARK: - Bluetooth's switch

/// macOS has a public way to see Bluetooth's switch and none to set it. The function below is not documented; the free tool blueutil switches Bluetooth
/// with it too. It is asked for by its name, so that the app starts all the same should it be gone one day. Not on the main thread: read() waits for
/// the user's answer to macOS's question.
private final class OPDBluetoothSwitch: NSObject, CBCentralManagerDelegate {
    private let line = DispatchQueue(label: "org.unixnu.OPDTouchControl.bluetooth")
    private var manager: CBCentralManager?

    func centralManagerDidUpdateState(_ central: CBCentralManager) {}

    /// 1 on, 0 off, -1 if macOS does not let this app use Bluetooth, or nothing answers. The first call of all makes macOS ask the user.
    func read() -> Int32 {
        if manager == nil {
            manager = CBCentralManager(delegate: self, queue: line, options: [CBCentralManagerOptionShowPowerAlertKey: false])
        }
        guard let manager else { return -1 }
        var quarters = CBCentralManager.authorization == .notDetermined ? 240 : 12
        while quarters > 0, CBCentralManager.authorization == .notDetermined || manager.state == .unknown || manager.state == .resetting {
            usleep(250_000)
            quarters -= 1
        }
        switch manager.state {
        case .poweredOn: return 1
        case .poweredOff: return 0
        default: return -1
        }
    }

    /// False: macOS does not let this app, or the function is gone. Then there is nothing to wait for.
    func turn(_ on: Bool) -> Bool {
        typealias SetPower = @convention(c) (Int32) -> Void
        guard CBCentralManager.authorization == .allowedAlways,
              let library = dlopen("/System/Library/Frameworks/IOBluetooth.framework/IOBluetooth", RTLD_LAZY),
              let function = dlsym(library, "IOBluetoothPreferenceSetControllerPowerState") else { return false }
        unsafeBitCast(function, to: SetPower.self)(on ? 1 : 0)
        return true
    }
}

// MARK: - The two parts

/// Blocks for seconds: only on the queue of OPDAirplaneStore.
private enum OPDAirplaneRadios {
    private static let bluetooth = OPDBluetoothSwitch()

    private static func readWifi() -> Int32 {
        guard let wifi = CWWiFiClient.shared().interface() else { return -1 }
        return wifi.powerOn() ? 1 : 0
    }

    /// Six seconds, or a little more, until a part is as it was told to be; Wi-Fi and Bluetooth answer before they are. -1 is "not yet" here: while its
    /// controller starts anew, Bluetooth is not to be seen.
    private static func wait(for want: Int32, _ read: () -> Int32) -> Int32 {
        let end = DispatchTime.now() + 6
        var now = read()
        while now != want, DispatchTime.now() < end {
            usleep(250_000)
            now = read()
        }
        return now
    }

    /// off: into airplane mode. Returns the number of OPDAirplane.h that holds now, and what the page has to say.
    static func go(off: Bool, kept before: Int32) -> (kept: Int32, end: OpdAirplaneEnd) {
        let way: Int32 = off ? 1 : 0
        let want: Int32 = off ? 0 : 1
        var now = OpdRadios(wifi: readWifi(), bluetooth: bluetooth.read())
        var kept = before
        if off {
            kept = opdAirplaneBegin(before, now)
            store(kept | Int32(OPD_AIR_BEGUN))   // before anything is switched
        }
        var tried: Int32 = 0, told: Int32 = 0
        while true {
            let part = opdAirplaneStep(kept, way, now, tried)
            if part == 0 { break }
            tried |= part
            if part == Int32(OPD_AIR_WIFI) {
                guard let wifi = CWWiFiClient.shared().interface() else { continue }
                try? wifi.setPower(!off)
                told |= part
                now.wifi = wait(for: want, readWifi)
            } else if bluetooth.turn(!off) {
                told |= part
                now.bluetooth = wait(for: want, bluetooth.read)
            }
        }
        let end = opdAirplaneEnd(kept, way, now, told)
        store(off ? kept : 0)   // last: if the app ends before, the switch is still on and can be used again
        return (off ? kept : 0, end)
    }

    private static func store(_ kept: Int32) {
        UserDefaults.standard.set(Int(kept), forKey: OPDAirplaneStore.preference)
        UserDefaults.standard.synchronize()
    }
}

// MARK: - Store

@MainActor
final class OPDAirplaneStore: ObservableObject {
    static let shared = OPDAirplaneStore()
    nonisolated static let preference = "OPDAirplaneMode"

    /// 0 = airplane mode is off. After a restart nothing is switched: macOS remembers Wi-Fi and Bluetooth by itself.
    @Published private(set) var kept: Int32 = opdAirplaneKept(UserDefaults.standard.integer(forKey: OPDAirplaneStore.preference))
    @Published private(set) var busy = false
    /// macOS asks the person whether this app may use Bluetooth. Until they have answered nothing is switched, for up to a minute.
    @Published private(set) var asking = false
    @Published private(set) var trouble: String? = opdAirplaneBegun(UserDefaults.standard.integer(forKey: OPDAirplaneStore.preference)) == 0 ? nil : OPDL10n.s(
        en: "Turning it on was interrupted, so some of these may still be on. Turn it off and on again.",
        zh: "上次打开时被中断，有些可能还开着。请关掉再打开一次。"
    )
    private static let queue = DispatchQueue(label: "org.unixnu.OPDTouchControl.airplane", qos: .userInitiated)

    var on: Bool { kept != 0 }

    func turn(_ on: Bool) {
        guard !busy, on != self.on else { return }
        busy = true
        asking = CBCentralManager.authorization == .notDetermined
        trouble = nil
        let before = kept
        Self.queue.async {
            let done = OPDAirplaneRadios.go(off: on, kept: before)
            Task { @MainActor in
                self.kept = done.kept
                self.busy = false
                self.asking = false
                self.trouble = Self.sentence(done.end, off: on)
            }
        }
    }

    private static func sentence(_ end: OpdAirplaneEnd, off: Bool) -> String? {
        var parts: [String] = []
        if end.failed & Int32(OPD_AIR_WIFI) != 0 { parts.append("Wi-Fi") }
        if end.failed & Int32(OPD_AIR_BLUETOOTH) != 0 { parts.append(OPDL10n.s(en: "Bluetooth", zh: "蓝牙")) }
        var text: [String] = []
        if !parts.isEmpty {
            let names = parts.joined(separator: OPDL10n.s(en: ", ", zh: "、"))
            text.append(off
                ? OPDL10n.s(en: "Could not be turned off: \(names).", zh: "没能关闭：\(names)。")
                : OPDL10n.s(en: "Could not be turned on again: \(names). Please turn it on by hand.", zh: "没能重新打开：\(names)。请手动打开。"))
        }
        if end.silent != 0 {
            text.append(off
                ? OPDL10n.s(en: "Bluetooth was told to turn off, but has not answered yet. Please check in a moment that it is off.", zh: "已经让蓝牙关闭，但它还没有回应。请稍等一下，再看看是否关了。")
                : OPDL10n.s(en: "Bluetooth was told to turn on, but has not answered yet. If it is still off in a moment, please turn it on by hand.", zh: "已经让蓝牙打开，但它还没有回应。稍等一下，如果还是关着，请手动打开。"))
        } else if end.left != 0, CBCentralManager.authorization == .allowedAlways {
            text.append(OPDL10n.s(en: "Bluetooth did not answer and was left as it is.", zh: "蓝牙没有回应，没有改动。"))
        } else if end.left != 0 {
            text.append(OPDL10n.s(
                en: "Bluetooth was left as it is, because macOS does not let this app use it. Allow it in System Settings > Privacy & Security > Bluetooth.",
                zh: "蓝牙没有改动，因为 macOS 不允许这个应用使用蓝牙。请在「系统设置 > 隐私与安全性 > 蓝牙」里允许。"
            ))
        }
        return text.isEmpty ? nil : text.joined(separator: " ")
    }
}

// MARK: - Section of the page

@available(macOS 26.0, *)
struct OPDAirplaneSection: View {
    @ObservedObject private var airplane = OPDAirplaneStore.shared

    var body: some View {
        Section(OPDL10n.s(en: "Airplane Mode", zh: "飞行模式")) {
            Toggle(OPDL10n.s(en: "Airplane mode", zh: "飞行模式"), isOn: Binding(get: { airplane.on }, set: { airplane.turn($0) }))
                .disabled(airplane.busy)
            if airplane.busy {
                Text(airplane.asking
                    ? OPDL10n.s(en: "macOS asks whether this app may use Bluetooth. Please answer: nothing is switched before that. Without an answer it goes on after a minute, with Wi-Fi only.", zh: "macOS 会询问是否允许这个应用使用蓝牙，请先回答：在那之前什么都不会改。一分钟没有回答，就只处理 Wi-Fi。")
                    : OPDL10n.s(en: "One moment…", zh: "正在切换…"))
                    .font(.caption).foregroundStyle(.secondary)
            }
            if let trouble = airplane.trouble {
                Text(trouble).font(.caption).foregroundStyle(.orange)
            }
            Text(OPDL10n.s(
                en: "Turns off Wi-Fi and Bluetooth. When you turn it off, each goes back to how it was before, even after a restart. A pen, keyboard or headphones on Bluetooth disconnect. You can turn on Wi-Fi or Bluetooth by hand meanwhile; they then stay on.",
                zh: "关闭 Wi-Fi 和蓝牙。关掉飞行模式后，它们各自恢复到之前的状态，中间重启过也一样。用蓝牙连接的手写笔、键盘和耳机会断开。飞行模式中可以手动打开 Wi-Fi 或蓝牙，之后会保持打开。"
            ))
            .font(.caption)
            .foregroundStyle(.secondary)
        }
    }
}
