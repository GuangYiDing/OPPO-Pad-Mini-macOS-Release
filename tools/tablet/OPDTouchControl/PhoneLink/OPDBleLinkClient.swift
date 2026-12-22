// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS CBCentralManager BLE GATT Client for OPDLink v1 (docs/38 PL2.2).
// Coexistence guardrails (docs/38 §6):
//   - ZERO BLE scanning when no Android device is paired (zero conflict with OPDPenBridge & AirDrop madv)
//   - Targeted scan strictly filtered to OPDLink Service UUID 8A3E0001-4F9C-4E12-9B31-0D2515000001
//   - Automatic MTU negotiation + 8-byte fragmentation/reassembly + AES-256-GCM session encryption

import CoreBluetooth
import CryptoKit
import Foundation

final class OPDBleLinkClient: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    private static let serviceCBUUID = CBUUID(string: OPDLinkConstants.serviceUUID)
    private static let telemetryCBUUID = CBUUID(string: OPDLinkConstants.telemetryCharUUID)
    private static let controlCBUUID = CBUUID(string: OPDLinkConstants.controlCharUUID)
    private static let eventCBUUID = CBUUID(string: OPDLinkConstants.eventStreamCharUUID)

    private let bleQueue = DispatchQueue(label: "org.unixnu.opdlink.ble", qos: .utility)
    private var central: CBCentralManager?
    private var connectedPeripheral: CBPeripheral?
    private var telemetryChar: CBCharacteristic?
    private var controlChar: CBCharacteristic?
    private var eventChar: CBCharacteristic?

    private let keychain: OPDLinkKeychainStore
    private let reassembler = OPDBleFragmentReassembler()
    private var cipher: OPDLinkCipherSession?
    private var nextMsgId: UInt16 = 1

    private var pairedAndroidDevices: [OPDPairedPhoneDevice] = []
    private var activeDeviceId: String?
    private var wantAutoConnect: Bool = false
    private var scanPauseTimer: DispatchSourceTimer?

    var onBluetoothStateChanged: ((CBManagerState) -> Void)?
    var onConnectionChanged: ((String?, Bool, String?) -> Void)? // (deviceId, connected, peripheralUUID)
    var onTelemetryUpdated: ((String, OPDPhoneTelemetry) -> Void)?
    var onControlResponse: ((String, OPDCtrlEnvelope) -> Void)?
    var onOtpReceived: ((String, OPDOtpMessage) -> Void)?
    var onNotificationReceived: ((String, OPDPhoneNotification) -> Void)?
    var onNotificationDismissed: ((String, String) -> Void)?
    var onClipboardReceived: ((String, OPDClipboardSyncPayload) -> Void)?

    init(keychain: OPDLinkKeychainStore) {
        self.keychain = keychain
        super.init()
    }

    /// Updates paired Android devices. Never initializes CBCentralManager or scans if empty!
    func updatePairedDevices(_ devices: [OPDPairedPhoneDevice], activeDeviceId: String?) {
        bleQueue.async { [weak self] in
            guard let self else { return }
            self.pairedAndroidDevices = devices.filter { $0.platform == .android }
            self.activeDeviceId = activeDeviceId ?? self.pairedAndroidDevices.first?.id
            if self.pairedAndroidDevices.isEmpty {
                self.wantAutoConnect = false
                self.disconnectCurrent()
                self.stopScanning()
                return
            }
            self.wantAutoConnect = true
            self.ensureCentralInitialized()
            if self.central?.state == .poweredOn && self.connectedPeripheral == nil {
                self.beginTargetedReconnect()
            }
        }
    }

    func triggerReconnectNow() {
        bleQueue.async { [weak self] in
            guard let self, !self.pairedAndroidDevices.isEmpty else { return }
            self.wantAutoConnect = true
            self.ensureCentralInitialized()
            if self.central?.state == .poweredOn {
                self.beginTargetedReconnect()
            }
        }
    }

    func disconnect() {
        bleQueue.async { [weak self] in
            self?.wantAutoConnect = false
            self?.stopScanning()
            self?.disconnectCurrent()
        }
    }

    func sendControlCommand(_ envelope: OPDCtrlEnvelope) {
        bleQueue.async { [weak self] in
            guard let self,
                  let p = self.connectedPeripheral,
                  let ch = self.controlChar,
                  let cipher = self.cipher,
                  let plain = try? JSONEncoder().encode(envelope),
                  let enc = try? cipher.encrypt(plain) else { return }
            self.writeFragmented(msgType: .ctrlReq, payload: enc, to: ch, on: p)
        }
    }

    func sendClipboard(_ clip: OPDClipboardSyncPayload) {
        bleQueue.async { [weak self] in
            guard let self,
                  let p = self.connectedPeripheral,
                  let ch = self.controlChar,
                  let cipher = self.cipher,
                  let plain = try? JSONEncoder().encode(clip),
                  let enc = try? cipher.encrypt(plain) else { return }
            self.writeFragmented(msgType: .clipboard, payload: enc, to: ch, on: p)
        }
    }

    private func ensureCentralInitialized() {
        guard central == nil else { return }
        central = CBCentralManager(delegate: self, queue: bleQueue, options: [
            CBCentralManagerOptionShowPowerAlertKey: false,
        ])
    }

    private func beginTargetedReconnect() {
        guard let cm = central, cm.state == .poweredOn, !pairedAndroidDevices.isEmpty else { return }

        // 1. Prefer direct retrievePeripherals for known UUIDs (0 radio scan overhead)
        let knownUUIDs = pairedAndroidDevices.compactMap { $0.blePeripheralUUID.flatMap(UUID.init(uuidString:)) }
        if !knownUUIDs.isEmpty {
            let retrieved = cm.retrievePeripherals(withIdentifiers: knownUUIDs)
            if let first = retrieved.first {
                connectedPeripheral = first
                first.delegate = self
                cm.connect(first, options: nil)
                return
            }
        }

        // 2. Fallback: low-duty targeted scan strictly for OPDLink Service UUID (auto-stops after 12s)
        cm.scanForPeripherals(withServices: [Self.serviceCBUUID], options: [
            CBCentralManagerScanOptionAllowDuplicatesKey: false,
        ])
        scanPauseTimer?.cancel()
        let timer = DispatchSource.makeTimerSource(queue: bleQueue)
        timer.schedule(deadline: .now() + 12.0)
        timer.setEventHandler { [weak self] in
            self?.stopScanning()
        }
        scanPauseTimer = timer
        timer.resume()
    }

    private func stopScanning() {
        scanPauseTimer?.cancel()
        scanPauseTimer = nil
        if central?.isScanning == true {
            central?.stopScan()
        }
    }

    private func disconnectCurrent() {
        if let p = connectedPeripheral {
            central?.cancelPeripheralConnection(p)
        }
        connectedPeripheral = nil
        telemetryChar = nil
        controlChar = nil
        eventChar = nil
        cipher = nil
        reassembler.reset()
    }

    private func writeFragmented(msgType: OPDLinkMsgType, payload: Data, to ch: CBCharacteristic, on p: CBPeripheral) {
        let mtu = max(20, min(p.maximumWriteValueLength(for: .withResponse), 512))
        nextMsgId &+= 1
        if nextMsgId == 0 { nextMsgId = 1 }
        guard let packets = try? OPDBleFragmentCodec.encode(msgType: msgType, msgId: nextMsgId, payload: payload, maxPacketSize: mtu) else {
            return
        }
        for pkt in packets {
            p.writeValue(pkt, for: ch, type: .withResponse)
        }
    }

    private func initiateEncryptedHello(on p: CBPeripheral, ch: CBCharacteristic) {
        guard let devId = activeDeviceId ?? pairedAndroidDevices.first?.id,
              let keyData = keychain.loadSecret(account: "master:\(devId)") else {
            return
        }
        let sessionNonce = OPDLinkCrypto.randomBytes(16)
        let masterKey = SymmetricKey(data: keyData)
        guard let session = try? OPDLinkCipherSession(masterKey: masterKey, sessionNonce: sessionNonce, isPadRole: true) else {
            return
        }
        self.cipher = session
        let helloObj: [String: String] = [
            "device_id": devId,
            "session_nonce": sessionNonce.opdBase64URLEncodedString(),
        ]
        if let helloData = try? JSONSerialization.data(withJSONObject: helloObj) {
            writeFragmented(msgType: .hello, payload: helloData, to: ch, on: p)
        }
    }

    // MARK: - CBCentralManagerDelegate

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        let st = central.state
        DispatchQueue.main.async { [weak self] in
            self?.onBluetoothStateChanged?(st)
        }
        if st == .poweredOn && wantAutoConnect && connectedPeripheral == nil && !pairedAndroidDevices.isEmpty {
            beginTargetedReconnect()
        } else if st != .poweredOn {
            stopScanning()
            connectedPeripheral = nil
            cipher = nil
            reassembler.reset()
        }
    }

    func centralManager(_ central: CBCentralManager,
                        didDiscover peripheral: CBPeripheral,
                        advertisementData: [String: Any],
                        rssi RSSI: NSNumber) {
        guard wantAutoConnect, connectedPeripheral == nil else { return }
        stopScanning()
        connectedPeripheral = peripheral
        peripheral.delegate = self
        central.connect(peripheral, options: nil)
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        reassembler.reset()
        peripheral.discoverServices([Self.serviceCBUUID])
        let devId = activeDeviceId ?? pairedAndroidDevices.first?.id
        let uuidStr = peripheral.identifier.uuidString
        DispatchQueue.main.async { [weak self] in
            self?.onConnectionChanged?(devId, true, uuidStr)
        }
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        let devId = activeDeviceId ?? pairedAndroidDevices.first?.id
        let uuidStr = peripheral.identifier.uuidString
        connectedPeripheral = nil
        telemetryChar = nil
        controlChar = nil
        eventChar = nil
        cipher = nil
        reassembler.reset()
        DispatchQueue.main.async { [weak self] in
            self?.onConnectionChanged?(devId, false, uuidStr)
        }
        if wantAutoConnect && !pairedAndroidDevices.isEmpty && central.state == .poweredOn {
            bleQueue.asyncAfter(deadline: .now() + 4.0) { [weak self] in
                self?.beginTargetedReconnect()
            }
        }
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        connectedPeripheral = nil
        cipher = nil
    }

    // MARK: - CBPeripheralDelegate

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard error == nil, let svcs = peripheral.services else { return }
        for svc in svcs where svc.uuid == Self.serviceCBUUID {
            peripheral.discoverCharacteristics([Self.telemetryCBUUID, Self.controlCBUUID, Self.eventCBUUID], for: svc)
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard error == nil, let chars = service.characteristics else { return }
        for ch in chars {
            if ch.uuid == Self.telemetryCBUUID {
                telemetryChar = ch
                peripheral.setNotifyValue(true, for: ch)
                peripheral.readValue(for: ch)
            } else if ch.uuid == Self.controlCBUUID {
                controlChar = ch
                peripheral.setNotifyValue(true, for: ch)
                initiateEncryptedHello(on: peripheral, ch: ch)
            } else if ch.uuid == Self.eventCBUUID {
                eventChar = ch
                peripheral.setNotifyValue(true, for: ch)
            }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard error == nil, let data = characteristic.value, !data.isEmpty else { return }
        let devId = activeDeviceId ?? pairedAndroidDevices.first?.id ?? peripheral.identifier.uuidString

        if characteristic.uuid == Self.telemetryCBUUID {
            if let tel = OPDPhoneTelemetry.decodeBinaryOrJSON(data) {
                DispatchQueue.main.async { [weak self] in
                    self?.onTelemetryUpdated?(devId, tel)
                }
            }
            return
        }

        // CONTROL & EVENT_STREAM carry 8-byte fragmented encrypted frames
        guard let assembled = reassembler.ingest(data) else { return }
        if assembled.msgType == .hello {
            return
        }
        guard let cipher = self.cipher,
              let plain = try? cipher.decrypt(assembled.payload) else {
            return
        }
        let dec = JSONDecoder()
        switch assembled.msgType {
        case .ctrlRsp:
            if let env = try? dec.decode(OPDCtrlEnvelope.self, from: plain) {
                DispatchQueue.main.async { [weak self] in
                    self?.onControlResponse?(devId, env)
                }
            }
        case .otp:
            if let otp = try? dec.decode(OPDOtpMessage.self, from: plain) {
                DispatchQueue.main.async { [weak self] in
                    self?.onOtpReceived?(devId, otp)
                }
            }
        case .notif:
            if var notif = try? dec.decode(OPDPhoneNotification.self, from: plain) {
                notif.deviceId = devId
                if notif.extractedCode == nil && !notif.sensitive {
                    if let ext = OPDOtpExtractor.extract(from: notif.body, title: notif.title) {
                        notif.has_otp = true
                        notif.extractedCode = ext.code
                    }
                }
                DispatchQueue.main.async { [weak self] in
                    self?.onNotificationReceived?(devId, notif)
                }
            }
        case .notifDismiss:
            if let env = try? dec.decode(OPDCtrlEnvelope.self, from: plain), let key = env.key {
                DispatchQueue.main.async { [weak self] in
                    self?.onNotificationDismissed?(devId, key)
                }
            }
        case .clipboard:
            if let clip = try? dec.decode(OPDClipboardSyncPayload.self, from: plain) {
                DispatchQueue.main.async { [weak self] in
                    self?.onClipboardReceived?(devId, clip)
                }
            }
        default:
            break
        }
    }
}
