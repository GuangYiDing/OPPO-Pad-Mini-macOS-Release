// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation
#if os(macOS)
import AppKit
#endif

extension OPDSideDockDefaults {
    // Import only active hardware-bar preferences, once per Aqua user.
    static func prepare(
        _ defaults: UserDefaults,
        readDomain: (String) -> [String: Any]? = UserDefaults.standard.persistentDomain(forName:)
    ) {
        let migrated = "Dock.ImportedStandaloneSettings"
        if !defaults.bool(forKey: migrated) {
            let current = readDomain(OPDLegacyDock.standalone.identifier) ?? [:]
            let dock = readDomain(OPDLegacyDock.original.identifier) ?? [:]
            let values: [String: Any?] = [
                desktopEnabled: nil,
                hideDuplicateIcons: nil,
                dockEnabled: dock["OPDDuoDock.Enabled"],
                autoDim: dock["OPDDuoDock.AutoDimV3"]
            ]
            for (key, value) in values where defaults.object(forKey: key) == nil {
                if let imported = current[key] ?? value { defaults.set(imported, forKey: key) }
            }
            defaults.set(true, forKey: migrated)
        }
        register(in: defaults)
    }
}

/// Previous sidebar installers used these exact bundle identifiers and paths.
enum OPDLegacyDock: String, CaseIterable {
    case standalone = "OPDTouchKit"
    case original = "OPDDuoDock"

    var identifier: String { "com.opd2515." + rawValue }

    func matchesApp(_ url: URL) throws -> Bool {
        guard url.lastPathComponent == rawValue + ".app",
              let info = try readPlist(url.appendingPathComponent("Contents/Info.plist")) else { return false }
        return info["CFBundleIdentifier"] as? String == identifier &&
            info["CFBundleExecutable"] as? String == rawValue
    }

    func matchesLoginItem(_ url: URL) throws -> Bool {
        guard url.lastPathComponent == identifier + ".plist",
              let plist = try readPlist(url), plist["Label"] as? String == identifier,
              let args = plist["ProgramArguments"] as? [String], let executable = args.first else { return false }
        if let program = plist["Program"], program as? String != executable { return false }
        return executable == "/Applications/\(rawValue).app/Contents/MacOS/\(rawValue)"
    }

    private func readPlist(_ url: URL) throws -> [String: Any]? {
        guard url.resolvingSymlinksInPath().path == url.standardizedFileURL.path else { return nil }
        let data: Data
        do {
            data = try Data(contentsOf: url)
        } catch let error as CocoaError where error.code == .fileReadNoSuchFile || error.code == .fileNoSuchFile {
            return nil
        }
        return try PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any]
    }

    typealias RetirementIssue = DuoRetirementIssue

    func loginItem(in home: URL) -> URL {
        home.appendingPathComponent("Library/LaunchAgents/\(identifier).plist")
    }

    // The application in /Applications may still be the login target of other accounts.
    func retireLoginItem(in home: URL, trash: (URL) throws -> Void) throws {
        let login = loginItem(in: home)
        guard try matchesLoginItem(login) else { return }
        do { try trash(login) }
        catch let error as CocoaError where error.code == .fileNoSuchFile {}
    }

    @MainActor
    static func retirePending(
        in defaults: UserDefaults, retire: @MainActor (OPDLegacyDock) async throws -> Void
    ) async -> [RetirementIssue] {
        let completed = "Dock.RetiredStandaloneApps"
        guard !defaults.bool(forKey: completed) else { return [] }
        var failed: [RetirementIssue] = []
        for dock in allCases {
            do {
                try await retire(dock)
            } catch {
                failed.append(RetirementIssue(name: dock.rawValue, reason: error.localizedDescription))
                NSLog("Could not retire %@: %@", dock.rawValue, error.localizedDescription)
            }
        }
        if failed.isEmpty { defaults.set(true, forKey: completed) }
        return failed
    }

    @MainActor
    func retire(in home: URL, app: URL, unload: @MainActor () async throws -> Void,
                trash: (URL) throws -> Void, terminate: @MainActor () async throws -> Void) async throws {
        // Verify each target independently. A damaged plist must not skip the other target.
        var readError: Error?
        let hasLogin: Bool
        do { hasLogin = try matchesLoginItem(loginItem(in: home)) }
        catch {
            hasLogin = false
            readError = error
        }
        if hasLogin { try await unload() }

        let installed: Bool
        do { installed = try matchesApp(app) }
        catch {
            installed = false
            readError = error
        }
        if installed { try await terminate() }
        if hasLogin { try retireLoginItem(in: home, trash: trash) }
        if let readError { throw readError }
    }

    #if os(macOS)
    @MainActor
    static func retireInstalledApps() async -> [RetirementIssue] {
        guard geteuid() >= 500, Bundle.main.bundleURL.path == "/Applications/OPDTouchControl.app" else { return [] }
        return await retirePending(in: .standard) { try await $0.retire() }
    }

    @MainActor
    private func retire() async throws {
        let files = FileManager.default
        let app = URL(fileURLWithPath: "/Applications/\(rawValue).app", isDirectory: true)
        try await retire(in: files.homeDirectoryForCurrentUser, app: app,
                         unload: unloadLoginItem,
                         trash: { try files.trashItem(at: $0, resultingItemURL: nil) }) {
            let instances = NSRunningApplication.runningApplications(withBundleIdentifier: identifier)
                .filter { $0.bundleURL?.path == app.path }
            for instance in instances { instance.terminate() }
            for _ in 0..<30 {
                if instances.allSatisfy(\.isTerminated) { break }
                try await Task.sleep(for: .milliseconds(100))
            }
            guard instances.allSatisfy(\.isTerminated) else { throw CocoaError(.fileWriteUnknown) }
        }
    }

    private func unloadLoginItem() async throws {
        let service = "gui/\(getuid())/\(identifier)"
        func launchctl(_ command: String) async throws -> Int32 {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: "/bin/launchctl")
            process.arguments = [command, service]
            process.standardOutput = FileHandle.nullDevice
            process.standardError = FileHandle.nullDevice
            return try await withCheckedThrowingContinuation { continuation in
                process.terminationHandler = { finished in
                    continuation.resume(returning: finished.terminationStatus)
                }
                do {
                    try process.run()
                } catch {
                    process.terminationHandler = nil
                    continuation.resume(throwing: error)
                }
            }
        }
        if try await launchctl("print") == 0, try await launchctl("bootout") != 0,
           try await launchctl("print") == 0 {
            throw CocoaError(.fileWriteNoPermission)
        }
    }
    #endif
}
