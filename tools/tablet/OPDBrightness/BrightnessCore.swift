// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation
import Darwin

enum BrightnessError: Error, LocalizedError {
    case profileConflict, interrupted, busy, unsupported, malformed, notReady, full, storage, writeBack, transport(Int32), badCLI
    var errorDescription: String? {
        switch self {
        case .profileConflict: return "本地亮度记忆与系统不一致，已暂停保存。请重新打开应用或运行 --apply 恢复本地记忆。"
        case .interrupted: return "检测到新的调整，已取消本次记忆。"
        case .busy: return "另一个进程正在更新亮度记忆，请稍后再试。"
        case .unsupported: return "当前系统不支持亮度记忆，请切换至支持该功能的内核。"
        case .malformed: return "亮度数据格式不符，已停止操作。"
        case .notReady: return "未获得有效光感，请亮屏并稍后再试。"
        case .full: return "已记满 8 种光线。相近光线可以更新，新增前请先清空。"
        case .storage: return "无法读取本地记忆，请检查个人文件夹中的配置。"
        case .writeBack: return "内核已更新，但本地保存失败。下次登录可能恢复旧值。"
        case .transport(let code): return "系统未完成此次操作（\(code)）。"
        case .badCLI: return "请使用 --login、--diagnostics、--probe、--stats、--status、--apply、--remember 5…100、--remember-current、--clear 或 --self-test。"
        }
    }
    static func from(_ code: Int32) -> Self {
        switch code {
        case ENOENT, ENOTSUP: return .unsupported
        case EAGAIN, EBUSY: return .notReady
        case ENOSPC: return .full
        case ECANCELED: return .interrupted
        default: return .transport(code)
        }
    }
}

struct BrightnessPoint: Codable, Equatable {
    var mlux: Int32
    var dbv: Int32
    var percent: Int { BrightnessState.percent(dbv) }
    func applies(at light: Int32) -> Bool {
        light >= 0 && abs(Int64(mlux) - Int64(light)) <= max(Int64(mlux) / 5, 12_000)
    }
}

struct BrightnessProfile: Codable, Equatable {
    var version: Int = 1
    var points: [BrightnessPoint]
    func validated() throws -> Self {
        guard version == 1, points.count <= 8,
              points.allSatisfy({ (0...200_000_000).contains($0.mlux) && (176...3515).contains($0.dbv) }),
              zip(points, points.dropFirst()).allSatisfy({
                  $0.mlux < $1.mlux && !$1.applies(at: $0.mlux)
              }) else {
            throw BrightnessError.malformed
        }
        return self
    }
    func cap(at light: Int32) -> BrightnessPoint? {
        points.filter { $0.applies(at: light) }.min { $0.dbv < $1.dbv }
    }
}

struct BrightnessState: Equatable {
    let mlux: Int32
    let dbv: Int32
    let enabled: Bool
    let requests: UInt32
    let profile: BrightnessProfile
    var canRemember: Bool { mlux >= 0 && dbv >= 175 }
    static func percent(_ dbv: Int32) -> Int { (Int(dbv) * 100 + 1757) / 3515 }
    var percent: Int { Self.percent(dbv) }
    init(_ words: [Int32]) throws {
        guard words.count == 24, words[0] == 1, words[1] == 0,
              (-1...200_000_000).contains(words[2]), (0...3515).contains(words[3]),
              (0...1).contains(words[4]), (0...8).contains(words[6]) else {
            throw BrightnessError.malformed
        }
        mlux = words[2]
        dbv = words[3]
        enabled = words[4] == 1
        requests = UInt32(bitPattern: words[7])
        profile = try BrightnessProfile(points: (0..<Int(words[6])).map {
            BrightnessPoint(mlux: words[8 + $0*2], dbv: words[9 + $0*2])
        }).validated()
    }
}

enum ProfileCommand {
    case load(BrightnessProfile), remember(Int32), current, clear, conditionalCurrent(BrightnessState)
    func words() throws -> [Int32] {
        var a = [Int32](repeating: 0, count: 24)
        a[0] = 1
        switch self {
        case .load(let profile):
            let points = try profile.validated().points
            a[1] = 1
            a[6] = Int32(points.count)
            for (i, pt) in points.enumerated() {
                a[8 + i*2] = pt.mlux
                a[9 + i*2] = pt.dbv
            }
        case .remember(let pct):
            guard (5...100).contains(pct) else { throw BrightnessError.badCLI }
            a[1] = 2
            a[5] = pct
        case .current: a[1] = 3
        case .clear: a[1] = 4
        case .conditionalCurrent(let start):
            guard start.enabled, start.canRemember else { throw BrightnessError.interrupted }
            a = try Self.load(start.profile).words()
            a[1] = 5
            a[2] = start.mlux
            a[3] = start.dbv
            a[4] = 1
            a[7] = Int32(bitPattern: start.requests)
        }
        return a
    }
}

protocol BrightnessTransport {
    func exchange(_ command: ProfileCommand?) throws -> BrightnessState
    func switchALS(_ enabled: Bool) throws
}

struct DriverTransport: BrightnessTransport {
    func exchange(_ command: ProfileCommand?) throws -> BrightnessState {
        var response = [Int32](repeating: 0, count: 24)
        var length = 96
        var request = try command?.words().map { $0.littleEndian } ?? []
        try response.withUnsafeMutableBytes { output in
            try request.withUnsafeMutableBytes { input in
                let result = sysctlbyname("kern.opd2515.als_profile", output.baseAddress, &length,
                                         command == nil ? nil : input.baseAddress, input.count)
                if result != 0 { throw BrightnessError.from(errno) }
            }
        }
        guard length == 96 else { throw BrightnessError.malformed }
        return try BrightnessState(response.map { Int32(littleEndian: $0) })
    }
    // Only the explicit foreground switch invokes this. Never called by profile restore.
    func switchALS(_ enabled: Bool) throws {
        var value: Int32 = enabled ? 1 : 0
        guard sysctlbyname("kern.opd2515.als_enable", nil, nil, &value, 4) == 0 else {
            throw BrightnessError.from(errno)
        }
    }
}

// Private profile and optional counters. No event log or identities.
struct ProfileStore {
    let directory: URL
    private let name = "profile.json"
    init(directory: URL = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Library/Application Support/OPDBrightness", isDirectory: true)) {
        self.directory = directory
    }
    private func folder(create: Bool) throws -> Int32? {
        if create && mkdir(directory.path, 0o700) != 0 && errno != EEXIST {
            throw BrightnessError.storage
        }
        let fd = open(directory.path, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
        if fd < 0 && !create && errno == ENOENT { return nil }
        guard fd >= 0 else { throw BrightnessError.storage }
        var info = stat()
        guard fstat(fd, &info) == 0, info.st_uid == getuid(), info.st_mode & 0o077 == 0 else {
            close(fd)
            throw BrightnessError.storage
        }
        return fd
    }
    // Keep the command and its atomic file replacement together, including
    // when a user runs the CLI while the menu app has a pending gesture.
    func withWriter<T>(_ body: () throws -> T) throws -> T {
        guard let dir = try folder(create: true) else { throw BrightnessError.storage }
        defer { close(dir) }
        guard flock(dir, LOCK_EX | LOCK_NB) == 0 else { throw BrightnessError.busy }
        return try body()
    }
    private func readFile(_ name: String) throws -> Data? {
        guard let dir = try folder(create: false) else { return nil }
        defer { close(dir) }
        let fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
        if fd < 0 && errno == ENOENT { return nil }
        guard fd >= 0 else { throw BrightnessError.storage }
        let handle = FileHandle(fileDescriptor: fd, closeOnDealloc: false)
        defer { close(fd) }
        var info = stat()
        guard fstat(fd, &info) == 0, info.st_uid == getuid(),
              info.st_mode & S_IFMT == S_IFREG, info.st_mode & 0o077 == 0, info.st_nlink == 1,
              (1...4096).contains(info.st_size),
              let data = try? handle.read(upToCount: 4097), data.count == info.st_size else { throw BrightnessError.storage }
        return data
    }
    func load() throws -> BrightnessProfile? {
        guard let data = try readFile(name) else { return nil }
        guard
              let value = try? JSONDecoder().decode(BrightnessProfile.self, from: data).validated()
        else { throw BrightnessError.storage }
        return value
    }
    func save(_ profile: BrightnessProfile) throws {
        try writeFile(name, content: JSONEncoder().encode(profile.validated()))
    }
    func diagnostic() throws -> MonitorStats? {
        guard let data = try readFile("monitor-v2.json") else { return nil }
        return try JSONDecoder().decode(MonitorStats.self, from:data)
    }
    func diagnostic(_ stats: MonitorStats) throws {
        try writeFile("monitor-v2.json", content: JSONEncoder().encode(stats))
    }
    private func writeFile(_ name: String, content: Data) throws {
        guard let dir = try folder(create: true) else { throw BrightnessError.storage }
        defer { close(dir) }
        let tmp = ".new-" + UUID().uuidString
        let fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0o600)
        guard fd >= 0 else { throw BrightnessError.storage }
        defer { close(fd); unlinkat(dir, tmp, 0) }
        try FileHandle(fileDescriptor: fd, closeOnDealloc: false).write(contentsOf: content)
        guard fsync(fd) == 0, renameat(dir, tmp, dir, name) == 0 else { throw BrightnessError.storage }
    }
}

struct BrightnessSession {
    let driver: BrightnessTransport
    let storage: ProfileStore
    init(driver: BrightnessTransport = DriverTransport(), storage: ProfileStore = ProfileStore()) {
        self.driver = driver
        self.storage = storage
    }
    func read() throws -> BrightnessState { try driver.exchange(nil) }
    // One startup restore. An absent file or matching profile causes no kernel write.
    func restore() throws -> BrightnessState {
        let current = try read()
        guard let saved = try storage.load(), current.profile != saved else { return current }
        return try storage.withWriter {
            let latest = try read()
            guard let saved = try storage.load(), latest.profile != saved else { return latest }
            let value = try driver.exchange(.load(saved))
            guard value.profile == saved else { throw BrightnessError.malformed }
            return value
        }
    }
    func remember(_ command: ProfileCommand, matching check: ReleaseCheck? = nil) throws -> BrightnessState {
        // Manual saves use operation 3. Automatic saves carry the release
        // snapshot so the kernel can detect changes after the final read.
        let request: ProfileCommand
        if let check {
            guard case .current = command else { throw BrightnessError.interrupted }
            request = .conditionalCurrent(check.start)
        } else {
            request = command
        }
        _ = try request.words()
        return try storage.withWriter {
            // Only an explicit reset may replace a conflicting or unreadable file.
            switch request {
            case .clear: break
            case .current, .remember, .load, .conditionalCurrent:
                let saved = try storage.load()
                let live = try read()
                if let saved, saved != live.profile { throw BrightnessError.profileConflict }
                if let check, !check.matches(live) { throw BrightnessError.interrupted }
            }
            let updated = try driver.exchange(request)
            do { try storage.save(updated.profile) } catch { throw BrightnessError.writeBack }
            return updated
        }
    }
}

// Validate the original candidate. Never re-anchor after another adjustment.
struct ReleaseCheck {
    fileprivate let start: BrightnessState
    init(start: BrightnessState) { self.start = start }
    private var samples = 0
    enum Result { case wait, save, cancel }
    func matches(_ state: BrightnessState) -> Bool {
        start.enabled && start.canRemember && state.enabled && state.canRemember &&
        state.requests == start.requests && state.dbv == start.dbv && state.profile == start.profile &&
        abs(Int64(state.mlux) - Int64(start.mlux)) <= max(12_000, Int64(start.mlux) / 5)
    }
    mutating func observe(_ state: BrightnessState) -> Result {
        guard matches(state) else { return .cancel }
        samples += 1
        return samples >= 3 ? .save : .wait
    }
}
