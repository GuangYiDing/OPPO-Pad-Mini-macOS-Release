// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ultra-low-latency (< 0.05 ms) local UNIX-domain datagram IPC shared between:
//   - OPDInputMethod.app (InputMethodKit + librime host)
//   - OPDTouchControl.app (iPadOS virtual keyboard + docked candidate bar)
//
// Zero launchd Mach bootstrap dependencies, auto-recovers across restarts,
// strictly user-private (0600 permissions under /tmp/opd2515-ime-<uid>-*.sock).

import Darwin
import Foundation

public struct OPDCandidateSnapshot: Codable, Equatable, Sendable {
    public let isComposing: Bool
    public let isAsciiMode: Bool
    public let preedit: String
    public let caretIndex: Int
    public let candidates: [String]
    public let highlightedIndex: Int
    public let page: Int
    public let isLastPage: Bool
    public let generation: UInt64
    public let schemaID: String
    public let rawInput: String
    public let t9Alternatives: [String]?
    public let t9FilterSyllable: String?
    public let t9Available: Bool

    private enum CodingKeys: String, CodingKey {
        case isComposing, isAsciiMode, preedit, caretIndex, candidates
        case highlightedIndex, page, isLastPage, generation
        case schemaID, rawInput, t9Alternatives, t9FilterSyllable, t9Available
    }

    public init(
        isComposing: Bool = false,
        isAsciiMode: Bool = false,
        preedit: String = "",
        caretIndex: Int = 0,
        candidates: [String] = [],
        highlightedIndex: Int = 0,
        page: Int = 0,
        isLastPage: Bool = true,
        generation: UInt64 = 0,
        schemaID: String = "",
        rawInput: String = "",
        t9Alternatives: [String]? = nil,
        t9FilterSyllable: String? = nil,
        t9Available: Bool = false
    ) {
        self.isComposing = isComposing
        self.isAsciiMode = isAsciiMode
        self.preedit = preedit
        self.caretIndex = caretIndex
        self.candidates = candidates
        self.highlightedIndex = highlightedIndex
        self.page = page
        self.isLastPage = isLastPage
        self.generation = generation
        self.schemaID = schemaID
        self.rawInput = rawInput
        self.t9Alternatives = t9Alternatives
        self.t9FilterSyllable = t9FilterSyllable
        self.t9Available = t9Available
    }

    public init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        isComposing = try container.decodeIfPresent(Bool.self, forKey: .isComposing) ?? false
        isAsciiMode = try container.decodeIfPresent(Bool.self, forKey: .isAsciiMode) ?? false
        preedit = try container.decodeIfPresent(String.self, forKey: .preedit) ?? ""
        caretIndex = try container.decodeIfPresent(Int.self, forKey: .caretIndex) ?? 0
        candidates = try container.decodeIfPresent([String].self, forKey: .candidates) ?? []
        highlightedIndex = try container.decodeIfPresent(Int.self, forKey: .highlightedIndex) ?? 0
        page = try container.decodeIfPresent(Int.self, forKey: .page) ?? 0
        isLastPage = try container.decodeIfPresent(Bool.self, forKey: .isLastPage) ?? true
        generation = try container.decodeIfPresent(UInt64.self, forKey: .generation) ?? 0
        schemaID = try container.decodeIfPresent(String.self, forKey: .schemaID) ?? ""
        rawInput = try container.decodeIfPresent(String.self, forKey: .rawInput) ?? ""
        t9Alternatives = try container.decodeIfPresent([String].self, forKey: .t9Alternatives)
        t9FilterSyllable = try container.decodeIfPresent(String.self, forKey: .t9FilterSyllable)
        t9Available = try container.decodeIfPresent(Bool.self, forKey: .t9Available) ?? false
    }

    public func encode(to encoder: Encoder) throws {
        var container = encoder.container(keyedBy: CodingKeys.self)
        try container.encode(isComposing, forKey: .isComposing)
        try container.encode(isAsciiMode, forKey: .isAsciiMode)
        try container.encode(preedit, forKey: .preedit)
        try container.encode(caretIndex, forKey: .caretIndex)
        try container.encode(candidates, forKey: .candidates)
        try container.encode(highlightedIndex, forKey: .highlightedIndex)
        try container.encode(page, forKey: .page)
        try container.encode(isLastPage, forKey: .isLastPage)
        try container.encode(generation, forKey: .generation)
        try container.encode(schemaID, forKey: .schemaID)
        try container.encode(rawInput, forKey: .rawInput)
        try container.encodeIfPresent(t9Alternatives, forKey: .t9Alternatives)
        try container.encodeIfPresent(t9FilterSyllable, forKey: .t9FilterSyllable)
        try container.encode(t9Available, forKey: .t9Available)
    }

    public func suppressingT9Fields() -> OPDCandidateSnapshot {
        OPDCandidateSnapshot(
            isComposing: isComposing,
            isAsciiMode: isAsciiMode,
            preedit: preedit,
            caretIndex: caretIndex,
            candidates: candidates,
            highlightedIndex: highlightedIndex,
            page: page,
            isLastPage: isLastPage,
            generation: generation
        )
    }

    public static let empty = OPDCandidateSnapshot()
}

public enum OPDIMEMessage: Codable, Equatable, Sendable {
    // OPDInputMethod -> OPDTouchControl
    case candidateUpdate(OPDCandidateSnapshot)
    case imePong
    case toggleVirtualKeyboard

    // OPDTouchControl -> OPDInputMethod
    case keyboardState(visible: Bool, isDocked: Bool)
    case externalKeyboardState(connected: Bool)
    case selectCandidate(index: Int, generation: UInt64)
    case selectSchema(schemaID: String, generation: UInt64)
    case applyT9SyllableFilter(syllable: String, generation: UInt64)
    case pageChange(delta: Int)
    case commitRaw
    case clearComposition
    case toggleAsciiMode
    case imePing
}

enum OPDT9Policy {
    static let schemaID = "t9"
    static let baseSchemaID = "rime_ice"

    static func advertisedCapability(
        usable: Bool,
        visible: Bool,
        externalKeyboardConnected: Bool
    ) -> Bool {
        usable && visible && !externalKeyboardConnected
    }

    static func acceptsGeneration(_ generation: UInt64, current: UInt64) -> Bool {
        generation == 0 || generation == current
    }

    static func acceptsSchemaRequest(schemaID: String, generation: UInt64, current: UInt64) -> Bool {
        if schemaID == baseSchemaID {
            return generation == 0 || generation == current
        }
        return generation == current
    }

    static func acceptsFilterRequest(generation: UInt64, current: UInt64) -> Bool {
        generation == current
    }

    static func acceptsT9SchemaResponse(schemaID: String, pendingSchemaID: String?, active: Bool = false) -> Bool {
        guard schemaID == OPDT9Policy.schemaID else { return false }
        // The first acknowledgement consumes the request. Subsequent snapshots
        // belong to the same active schema until an exit is requested.
        if let pendingSchemaID { return pendingSchemaID == OPDT9Policy.schemaID }
        return active
    }

    static func acceptsFreshSchemaResponse(
        schemaID: String,
        pendingSchemaID: String?,
        active: Bool = false,
        responseGeneration: UInt64,
        pendingGeneration: UInt64?
    ) -> Bool {
        acceptsT9SchemaResponse(schemaID: schemaID, pendingSchemaID: pendingSchemaID, active: active) &&
            (pendingGeneration == nil || responseGeneration > (pendingGeneration ?? 0))
    }

    static func shouldClearPendingSchema(afterResponse schemaID: String, pendingSchemaID: String?) -> Bool {
        schemaID == baseSchemaID || (schemaID != OPDT9Policy.schemaID && pendingSchemaID != baseSchemaID)
    }

    static func acceptsBaseSchemaResponse(
        responseGeneration: UInt64,
        pendingGeneration: UInt64?
    ) -> Bool {
        pendingGeneration == nil || responseGeneration > (pendingGeneration ?? 0)
    }

    static func shouldRequestT9Exit(
        schemaID: String,
        active: Bool,
        responseGeneration: UInt64,
        pendingSchemaID: String?,
        pendingGeneration: UInt64?
    ) -> Bool {
        guard schemaID == OPDT9Policy.schemaID, !active, responseGeneration > 0 else { return false }
        if pendingSchemaID == nil { return true }
        return pendingSchemaID == OPDT9Policy.baseSchemaID &&
            (pendingGeneration == nil || responseGeneration > (pendingGeneration ?? 0))
    }

    static func selectableSchema(requested: String, canUseT9: Bool) -> String? {
        if requested == schemaID { return canUseT9 ? requested : nil }
        if requested == baseSchemaID { return requested }
        return nil
    }

    static func canEnable(
        t9Available: Bool,
        inputSourceID: String,
        isPasswordContext: Bool,
        secureEventInputEnabled: Bool,
        lockScreenActive: Bool,
        externalKeyboardConnected: Bool
    ) -> Bool {
        t9Available && inputSourceID.lowercased().contains("opdrime") &&
            !isPasswordContext && !secureEventInputEnabled &&
            !lockScreenActive && !externalKeyboardConnected
    }
}

public enum OPDKeyboardIPCPaths {
    public static func keyboardSocketPath(uid: uid_t = getuid()) -> String {
        "/tmp/opd2515-ime-\(uid)-kbd.sock"
    }
    public static func inputMethodSocketPath(uid: uid_t = getuid()) -> String {
        "/tmp/opd2515-ime-\(uid)-im.sock"
    }
}

/// Non-blocking UNIX-domain SOCK_DGRAM endpoint with DispatchSource receive handler.
public final class OPDDatagramEndpoint: @unchecked Sendable {
    private let localPath: String
    private let peerPath: String
    private var fd: Int32 = -1
    private var boundInode: ino_t = 0
    private var readSource: DispatchSourceRead?
    private let ioQueue: DispatchQueue
    private let queueKey = DispatchSpecificKey<Bool>()
    private let encoder = JSONEncoder()
    private let decoder = JSONDecoder()

    public var onMessage: ((OPDIMEMessage) -> Void)?

    public init(localPath: String, peerPath: String, queueLabel: String) {
        self.localPath = localPath
        self.peerPath = peerPath
        self.ioQueue = DispatchQueue(label: queueLabel, qos: .userInteractive)
        self.ioQueue.setSpecific(key: queueKey, value: true)
    }

    deinit {
        stop()
    }

    private func onIOQueue<T>(_ body: () -> T) -> T {
        if DispatchQueue.getSpecific(key: queueKey) == true {
            return body()
        }
        return ioQueue.sync(execute: body)
    }

    @discardableResult
    public func start() -> Bool {
        onIOQueue { startLocked() }
    }

    private func startLocked() -> Bool {
        stopLocked()
        let s = socket(AF_UNIX, SOCK_DGRAM, 0)
        guard s >= 0 else { return false }

        // Increase datagram buffer for large candidate pages (up to 64 KiB)
        var bufSize: Int32 = 65536
        _ = setsockopt(s, SOL_SOCKET, SO_RCVBUF, &bufSize, socklen_t(MemoryLayout<Int32>.size))
        _ = setsockopt(s, SOL_SOCKET, SO_SNDBUF, &bufSize, socklen_t(MemoryLayout<Int32>.size))
        var noSigPipe: Int32 = 1
        _ = setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, socklen_t(MemoryLayout<Int32>.size))
        _ = fcntl(s, F_SETFL, O_NONBLOCK)

        unlink(localPath)
        guard var addr = makeSockAddr(path: localPath) else {
            close(s)
            return false
        }
        let bindRC = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                bind(s, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bindRC == 0 else {
            close(s)
            return false
        }
        chmod(localPath, 0o600)
        var st = stat()
        if stat(localPath, &st) == 0 {
            boundInode = st.st_ino
        } else {
            boundInode = 0
        }
        fd = s

        let src = DispatchSource.makeReadSource(fileDescriptor: s, queue: ioQueue)
        src.setEventHandler { [weak self] in
            self?.drainIncoming()
        }
        src.setCancelHandler {
            close(s)
        }
        readSource = src
        src.resume()
        return true
    }

    public func stop() {
        onIOQueue { stopLocked() }
    }

    private func stopLocked() {
        let hadSocket = (readSource != nil || fd >= 0)
        if let src = readSource {
            src.cancel()
            readSource = nil
            fd = -1
        } else if fd >= 0 {
            close(fd)
            fd = -1
        }
        if hadSocket && boundInode != 0 {
            // Only unlink if localPath still points to our own bound socket inode
            // (prevents a dying old process from unlinking a newly spawned instance's socket).
            var st = stat()
            if stat(localPath, &st) == 0 && st.st_ino == boundInode {
                unlink(localPath)
            }
        }
        boundInode = 0
    }

    public func send(_ message: OPDIMEMessage) {
        guard let data = try? encoder.encode(message) else { return }
        ioQueue.async { [weak self] in
            guard let self, self.fd >= 0 else { return }
            guard var dst = self.makeSockAddr(path: self.peerPath) else { return }
            data.withUnsafeBytes { raw in
                guard let base = raw.baseAddress else { return }
                _ = withUnsafePointer(to: &dst) { ptr in
                    ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                        sendto(self.fd, base, raw.count, 0, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
                    }
                }
            }
        }
    }

    private func drainIncoming() {
        var buf = [UInt8](repeating: 0, count: 65536)
        while fd >= 0 {
            let n = recv(fd, &buf, buf.count, 0)
            if n <= 0 { break }
            let data = Data(bytes: buf, count: n)
            if let msg = try? decoder.decode(OPDIMEMessage.self, from: data) {
                onMessage?(msg)
            }
        }
    }

    private func makeSockAddr(path: String) -> sockaddr_un? {
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = Array(path.utf8)
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        guard bytes.count < maxLen else { return nil }
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            raw.initializeMemory(as: UInt8.self, repeating: 0)
            for i in 0..<bytes.count {
                raw[i] = bytes[i]
            }
        }
        return addr
    }
}
