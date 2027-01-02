// SPDX-License-Identifier: BSD-2-Clause-Patent

import Darwin
import Foundation
import IOKit

private enum DuoHwABI {
    static let serviceName = "Opd2515DuoBarService"
    static let memPixels: UInt32 = 0
    static let selGetInfo: UInt32 = 0
    static let selPresent: UInt32 = 1
    static let selReadTouch: UInt32 = 3
    static let selLayoutReady: UInt32 = 4
    static let touchRingCap = 32
}

struct DuoHardwareTouch {
    let seq: UInt32
    let count: UInt32
    let id: Int32
    let x: Int
    let y: Int
    let cancelled: Bool
    let timestamp: TimeInterval
}

/// Owns the IOKit connection, mapped staging buffers and Mach notification port.
@MainActor
final class DuoHardwareSession {
    enum PresentResult {
        case success, busy, failure

        fileprivate init(_ status: kern_return_t) {
            if status == KERN_SUCCESS {
                self = .success
            } else if OPDDuoPresentBusy(status) {
                self = .busy
            } else {
                self = .failure
            }
        }
    }

    static let touchRingCapacity = DuoHwABI.touchRingCap

    private var conn: io_connect_t = 0
    private var pixelBase: UnsafeMutableRawPointer?
    private var notifyPort: mach_port_t = mach_port_t(MACH_PORT_NULL)
    private var machSource: DispatchSourceMachReceive?

    private(set) var barPx: Int = 0
    private(set) var panelW: Int = 1680
    private(set) var panelH: Int = 2520
    private(set) var strideBytes: Int = 6720
    private var bufOffsets: [Int] = [0, 0x100000]
    private var nextBufIdx: Int = 0

    var isConnected: Bool { conn != 0 && barPx > 0 && pixelBase != nil && machSource != nil }

    // Published only when the kernel actually reserves a camera strip. Querying
    // the service never opens a user client or enables bar input on the lock screen.
    static func hasCameraStrip() -> Bool {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(DuoHwABI.serviceName))
        guard service != 0 else { return false }
        IOObjectRelease(service)
        return true
    }

    func connect(onTouchAvailable: @escaping @MainActor () -> Void) -> Bool {
        guard conn == 0 else { return false }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(DuoHwABI.serviceName))
        guard service != 0 else { return false }
        defer { IOObjectRelease(service) }

        var opened: io_connect_t = 0
        guard IOServiceOpen(service, mach_task_self_, 0, &opened) == KERN_SUCCESS, opened != 0 else {
            return false
        }

        var outInfo = [UInt64](repeating: 0, count: 6)
        var outCount: UInt32 = 6
        guard IOConnectCallScalarMethod(opened, DuoHwABI.selGetInfo, nil, 0, &outInfo, &outCount) == KERN_SUCCESS,
              outCount == 6, (64...152).contains(outInfo[0]), outInfo[0] % 8 == 0,
              outInfo[1] == 1680, outInfo[2] == 2520, outInfo[3] == 6720,
              outInfo[4] == 0, outInfo[5] == 0x100000 else {
            IOServiceClose(opened)
            return false
        }
        let infoBarPx = Int(outInfo[0])
        let infoPanelW = Int(outInfo[1])
        let infoStride = Int(outInfo[3])
        let infoOffsets = [Int(outInfo[4]), Int(outInfo[5])]
        var pixAddr: mach_vm_address_t = 0
        var pixSz: mach_vm_size_t = 0
        guard IOConnectMapMemory64(opened, DuoHwABI.memPixels, mach_task_self_, &pixAddr, &pixSz, IOOptionBits(kIOMapAnywhere)) == KERN_SUCCESS,
              pixAddr != 0, pixSz >= 0x200000 else {
            IOServiceClose(opened)
            return false
        }

        conn = opened
        pixelBase = UnsafeMutableRawPointer(bitPattern: UInt(pixAddr))
        barPx = infoBarPx
        panelW = infoPanelW
        panelH = Int(outInfo[2])
        strideBytes = infoStride
        bufOffsets = infoOffsets

        guard setupTouchNotificationPort(onTouchAvailable: onTouchAvailable) else {
            disconnect()
            return false
        }
        return true
    }

    func disconnect() {
        let portToReleaseIfNoSource = (machSource == nil) ? notifyPort : mach_port_t(MACH_PORT_NULL)
        if conn != 0 {
            // Let kernel Opd2515DuoBarUserClient::clientClose() disable the DPU
            // overlay atomically only if this client is still `activeClient`, so
            // a terminating LoginWindow client never blacks out a newly-attached
            // Aqua user-session client.
            if notifyPort != mach_port_t(MACH_PORT_NULL) {
                IOConnectSetNotificationPort(conn, 0, mach_port_t(MACH_PORT_NULL), 0)
            }
            if let pix = pixelBase {
                IOConnectUnmapMemory64(conn, DuoHwABI.memPixels, mach_task_self_, mach_vm_address_t(UInt(bitPattern: pix)))
                pixelBase = nil
            }
            IOServiceClose(conn)
            conn = 0
        }
        notifyPort = mach_port_t(MACH_PORT_NULL)
        if let src = machSource {
            // Cancel handler owns releasing the Mach receive right after GCD finishes
            // draining the source, avoiding deallocating a live dispatch source port.
            machSource = nil
            src.cancel()
        } else if portToReleaseIfNoSource != mach_port_t(MACH_PORT_NULL) {
            mach_port_mod_refs(mach_task_self_, portToReleaseIfNoSource, MACH_PORT_RIGHT_RECEIVE, -1)
        }
        barPx = 0
    }

    func disableOverlay() -> Bool {
        present(bufIdx: 0, enable: false) == KERN_SUCCESS
    }

    func submit(pixels: [UInt32], rotationDeg: Int) -> PresentResult {
        guard let pixelBase, pixels.count == panelW * barPx else { return .failure }
        let idx = nextBufIdx
        let dstPtr = pixelBase.advanced(by: bufOffsets[idx]).assumingMemoryBound(to: UInt32.self)
        pixels.withUnsafeBufferPointer { srcBuf in
            guard let srcPtr = srcBuf.baseAddress else { return }
            DuoHardwareOrientation.blitLogicalToPhysical(
                src: srcPtr,
                dst: dstPtr,
                panelW: panelW,
                barPx: barPx,
                rotationDeg: rotationDeg
            )
        }
        let result = present(bufIdx: idx, enable: true)
        if result == KERN_SUCCESS { nextBufIdx = 1 - idx }
        return PresentResult(result)
    }

    func layoutReady() -> PresentResult {
        PresentResult(IOConnectCallScalarMethod(conn, DuoHwABI.selLayoutReady, nil, 0, nil, nil))
    }

    private func present(bufIdx: Int, enable: Bool) -> kern_return_t {
        guard conn != 0 else { return KERN_FAILURE }
        var input: [UInt64] = [UInt64(bufIdx), enable ? 1 : 0]
        var output: [UInt64] = [0, 0, 0]
        var outCount: UInt32 = 3
        return IOConnectCallScalarMethod(conn, DuoHwABI.selPresent, &input, 2, &output, &outCount)
    }

    private func setupTouchNotificationPort(onTouchAvailable: @escaping @MainActor () -> Void) -> Bool {
        var port: mach_port_t = mach_port_t(MACH_PORT_NULL)
        guard mach_port_allocate(mach_task_self_, MACH_PORT_RIGHT_RECEIVE, &port) == KERN_SUCCESS else { return false }
        guard mach_port_insert_right(mach_task_self_, port, port, mach_msg_type_name_t(MACH_MSG_TYPE_MAKE_SEND)) == KERN_SUCCESS else {
            mach_port_mod_refs(mach_task_self_, port, MACH_PORT_RIGHT_RECEIVE, -1)
            return false
        }
        let regRc = IOConnectSetNotificationPort(conn, 0, port, 0)
        // Release the userland send right regardless of outcome: IOKit holds its own
        // send right on success, and on failure the receive right is released below.
        mach_port_deallocate(mach_task_self_, port)
        guard regRc == KERN_SUCCESS else {
            mach_port_mod_refs(mach_task_self_, port, MACH_PORT_RIGHT_RECEIVE, -1)
            return false
        }
        notifyPort = port
        let src = DispatchSource.makeMachReceiveSource(port: port, queue: .main)
        let registeredPort = port
        src.setEventHandler { [weak self] in
            guard let self, self.notifyPort == registeredPort else { return }
            onTouchAvailable()
        }
        src.setCancelHandler {
            mach_port_mod_refs(mach_task_self_, registeredPort, MACH_PORT_RIGHT_RECEIVE, -1)
        }
        src.resume()
        machSource = src
        return true
    }

    func drainNotifications() {
        // Drain pending tiny Mach notifications non-blockingly.
        var buf = [UInt8](repeating: 0, count: 64)
        while notifyPort != mach_port_t(MACH_PORT_NULL) {
            let kr: kern_return_t = buf.withUnsafeMutableBytes { raw in
                guard let hdr = raw.baseAddress?.assumingMemoryBound(to: mach_msg_header_t.self) else {
                    return KERN_FAILURE
                }
                return mach_msg(
                    hdr,
                    MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                    0,
                    mach_msg_size_t(raw.count),
                    notifyPort,
                    0,
                    mach_port_t(MACH_PORT_NULL)
                )
            }
            if kr != KERN_SUCCESS { break }
        }
    }

    // Copy one complete frame under the kernel's producer lock. A callback can
    // synchronously close the connection without invalidating this sample.
    func readTouch(after cursor: UInt64) -> DuoHardwareTouch? {
        var input = cursor
        var values = [UInt64](repeating: 0, count: 7)
        var count: UInt32 = 7
        guard conn != 0,
              IOConnectCallScalarMethod(conn, DuoHwABI.selReadTouch, &input, 1, &values, &count) == KERN_SUCCESS,
              count == 7, values[0] <= UInt32.max, values[1] <= 4,
              values[3] < panelW, values[4] < barPx else { return nil }
        return DuoHardwareTouch(
            seq: UInt32(values[0]), count: UInt32(values[1]), id: Int32(truncatingIfNeeded: values[2]),
            x: Int(values[3]), y: Int(values[4]), cancelled: values[5] != 0,
            timestamp: Double(values[6]) / 1_000_000
        )
    }
}
