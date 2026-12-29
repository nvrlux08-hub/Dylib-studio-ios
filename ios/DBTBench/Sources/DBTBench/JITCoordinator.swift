// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from SiliconShift/Husk built-in JIT (GPL-2.0-or-later);
// see Resources/legal/ in the app bundle. Trimmed to DBT Bench's
// needs: pairing-file import, LocalDevVPN, Bonjour RemotePairing
// discovery, helper prepare/enable, region claim, StikDebug fallback.
import Foundation
import Network
import SwiftUI
import UIKit
import CBench

enum DBTJITLog {
    static func log(_ category: String, _ message: String) {
        NSLog("[DBTJIT %@] %@", category, message)
    }
}

/// The RPPairing file built-in StikJIT authenticates with. Stored in
/// Documents/StikJIT/pairingFile.plist (visible via Finder file
/// sharing). Device-sensitive: only ever sent to our own helper.
enum JITPairingFileStore {
    static var directory: URL {
        FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("StikJIT", isDirectory: true)
    }
    static var url: URL { directory.appendingPathComponent("pairingFile.plist") }
    static var exists: Bool { FileManager.default.fileExists(atPath: url.path) }

    static func data() throws -> Data { try Data(contentsOf: url) }

    static func importFile(from source: URL) throws {
        let scoped = source.startAccessingSecurityScopedResource()
        defer { if scoped { source.stopAccessingSecurityScopedResource() } }
        try store(try Data(contentsOf: source))
    }

    /// Validates an RPPairing plist and makes it the pairing file.
    static func store(_ data: Data) throws {
        guard PairingFileValidator.isValid(data) else {
            throw NSError(domain: "DBTJIT", code: 10,
                          userInfo: [NSLocalizedDescriptionKey:
                            "That is not a remote pairing file. Make one with the StikDebug pairing-file guide and try again."])
        }
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        try data.write(to: url, options: .atomic)
    }

}

/// LocalDevVPN: the helper reaches this device through its tunnel.
enum LocalDevVPN {
    static let appStore = URL(string: "https://apps.apple.com/us/app/localdevvpn/id6755608044")!
    /// `enable` connects the VPN; `scheme` returns to DBT Bench after.
    static let connect = URL(string: "localdevvpn://enable?scheme=dbtbench")!

    static var isInstalled: Bool {
        UIApplication.shared.canOpenURL(URL(string: "localdevvpn://")!)
    }

    /// Tunnel up: a utun interface with an address in 10.7.0.0/16
    /// (LocalDevVPN routes to this device at 10.7.0.1).
    static var isConnected: Bool {
        var list: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&list) == 0, let first = list else { return false }
        defer { freeifaddrs(list) }
        for p in sequence(first: first, next: { $0.pointee.ifa_next }) {
            let ifa = p.pointee
            guard (ifa.ifa_flags & UInt32(IFF_UP)) != 0,
                  let sa = ifa.ifa_addr,
                  sa.pointee.sa_family == UInt8(AF_INET) else { continue }
            let ip = sa.withMemoryRebound(to: sockaddr_in.self, capacity: 1) {
                UInt32(bigEndian: $0.pointee.sin_addr.s_addr)
            }
            if ip >> 16 == 0x0a07, String(cString: ifa.ifa_name).hasPrefix("utun") {
                return true
            }
        }
        return false
    }

    @MainActor static func open() {
        DBTJITLog.log("jit", "LocalDevVPN \(isInstalled ? "connect" : "app-store")")
        UIApplication.shared.open(isInstalled ? connect : appStore)
    }
}

/// The device advertises RemotePairing on a port it picks at boot;
/// StikJIT defaults to the old fixed 49152. Discover the advertised
/// port via Bonjour `_remotepairing._tcp` so enable keeps working
/// after reboots. nil = helper falls back (resolver/scan/default).
enum RemotePairingPortDiscovery {
    private static let serviceType = "_remotepairing._tcp"
    private static let queue = DispatchQueue(
        label: "com.lazy.arm64dbt.bench.remotepairing-discovery", qos: .utility)
    private static let lock = NSLock()
    private static var cachedPort: UInt16?
    private static var lastFailure: Date?

    static func resolve(timeout: TimeInterval = 3,
                        completion: @escaping (UInt16?) -> Void) {
        lock.lock()
        if let cachedPort {
            lock.unlock()
            DispatchQueue.main.async { completion(cachedPort) }
            return
        }
        if let lastFailure, Date().timeIntervalSince(lastFailure) < 30 {
            lock.unlock()
            DispatchQueue.main.async { completion(nil) }
            return
        }
        lock.unlock()

        queue.async {
            let port = discover(timeout: timeout)
            lock.lock()
            if let port { cachedPort = port; lastFailure = nil }
            else { lastFailure = Date() }
            lock.unlock()
            DBTJITLog.log("jit", "RemotePairing port "
                          + (port.map { String($0) } ?? "not found; helper fallback"))
            DispatchQueue.main.async { completion(port) }
        }
    }

    private static func discover(timeout: TimeInterval) -> UInt16? {
        let parameters = NWParameters.tcp
        parameters.includePeerToPeer = true
        let browser = NWBrowser(for: .bonjour(type: serviceType, domain: nil),
                                using: parameters)
        let semaphore = DispatchSemaphore(value: 0)
        let resultLock = NSLock()
        var finished = false
        var resolvedPort: UInt16?
        var pendingConnection: NWConnection?

        func finish(_ port: UInt16?) {
            resultLock.lock()
            if !finished {
                finished = true
                resolvedPort = port
                semaphore.signal()
            }
            resultLock.unlock()
        }
        func hasFinished() -> Bool {
            resultLock.lock(); defer { resultLock.unlock() }
            return finished
        }

        browser.browseResultsChangedHandler = { results, _ in
            guard !hasFinished() else { return }
            let preferred = results.first {
                $0.interfaces.contains { $0.name == "lo0" }
            } ?? results.first
            guard let result = preferred, case .service = result.endpoint
            else { return }
            resultLock.lock()
            let already = pendingConnection != nil
            if !already {
                pendingConnection = NWConnection(to: result.endpoint,
                                                 using: parameters)
            }
            let connection = pendingConnection
            resultLock.unlock()
            guard !already, let connection else { return }
            connection.stateUpdateHandler = { state in
                switch state {
                case .ready:
                    if let remote = connection.currentPath?.remoteEndpoint,
                       case .hostPort(_, let port) = remote {
                        finish(port.rawValue)
                    } else { finish(nil) }
                case .failed, .cancelled:
                    finish(nil)
                default:
                    break
                }
            }
            connection.start(queue: queue)
        }
        browser.stateUpdateHandler = { state in
            switch state {
            case .failed, .cancelled: finish(nil)
            default: break
            }
        }
        browser.start(queue: queue)
        _ = semaphore.wait(timeout: .now() + timeout)
        browser.cancel()
        resultLock.lock()
        let toCancel = pendingConnection
        resultLock.unlock()
        toCancel?.cancel()
        resultLock.lock(); defer { resultLock.unlock() }
        return resolvedPort
    }
}

@_silgen_name("csops")
private func csops(_ pid: Int32, _ ops: Int32,
                   _ useraddr: UnsafeMutableRawPointer?,
                   _ usersize: Int) -> Int32

@MainActor
final class JITCoordinator: ObservableObject {
    static let shared = JITCoordinator()

    @Published private(set) var hasPairing = JITPairingFileStore.exists
    @Published private(set) var vpnInstalled = false
    @Published private(set) var vpnConnected = false
    @Published private(set) var jitEnabled = false
    @Published private(set) var busy = false
    @Published private(set) var status: String?
    @Published private(set) var error: String?
    @Published private(set) var prepared = false
    /// Bumped when JIT becomes usable; the bench model re-probes.
    @Published private(set) var jitGeneration = 0

    private init() { refresh() }

    func refresh() {
        hasPairing = JITPairingFileStore.exists
        vpnInstalled = LocalDevVPN.isInstalled
        vpnConnected = LocalDevVPN.isConnected
        if !jitEnabled {
            var buf = [CChar](repeating: 0, count: 512)
            jitEnabled = cbench_jit_available(&buf, 512) != 0
        }
    }

    var unavailableReason: String? { DBTBuiltInJIT.unavailableReason }

    func importPairingFile(_ source: URL) {
        do {
            try JITPairingFileStore.importFile(from: source)
            hasPairing = true
            prepared = false
            status = "Pairing file imported."
            error = nil
            DBTJITLog.log("jit", "pairing file imported")
        } catch {
            self.error = error.localizedDescription
        }
    }

    /// Check LocalDevVPN + Developer Disk Image (download/mount/verify).
    func prepare() {
        guard let pairing = pairingOrError() else { return }
        busy = true
        error = nil
        status = "Checking LocalDevVPN and the Developer Disk Image…"
        RemotePairingPortDiscovery.resolve { [weak self] port in
            guard let self else { return }
            DBTBuiltInJIT.send(.prepare(pairingData: pairing, rsdPort: port)) { result in
                self.busy = false
                switch result {
                case .success(let response):
                    self.prepared = response.success
                    self.status = response.success ? response.message : nil
                    self.error = response.success ? nil : response.message
                case .failure(let failure):
                    self.prepared = false
                    self.status = nil
                    self.error = failure.localizedDescription
                }
                self.refresh()
            }
        }
    }

    /// Enable JIT: helper attaches via RemotePairing/LocalDevVPN and
    /// runs dbt-jit.js; once CS_DEBUGGED is set we claim the code
    /// cache region (brk prepare) and detach, all without relaunch.
    func enable() {
        guard !busy else { return }
        guard let pairing = pairingOrError() else { return }
        guard let script = Self.scriptBase64 else {
            error = "DBT Bench's JIT script is missing from this installation. Reinstall DBT Bench."
            return
        }
        refresh()
        if vpnInstalled && !vpnConnected {
            status = "LocalDevVPN is not connected — opening it. Come back here and tap Enable JIT again."
            LocalDevVPN.open()
            return
        }
        busy = true
        error = nil
        status = "Starting the built-in JIT helper…"
        DBTJITLog.log("jit", "enabling JIT with built-in helper")
        var readiness: Timer?
        var finished = false
        let finish: (String?) -> Void = { [weak self] failure in
            guard let self, !finished else { return }
            finished = true
            readiness?.invalidate()
            busy = false
            if let failure {
                status = nil
                error = failure
                DBTJITLog.log("jit", "built-in JIT failed: \(failure)")
            } else {
                jitEnabled = true
                jitGeneration += 1
                status = "JIT is on (built-in helper)."
                error = nil
                DBTJITLog.log("jit", "JIT enabled via built-in helper")
            }
            refresh()
        }

        RemotePairingPortDiscovery.resolve { [weak self] port in
            DBTBuiltInJIT.send(
                .enable(targetPID: getpid(), pairingData: pairing,
                        scriptBase64: script, rsdPort: port),
                started: {
                    self?.status = "Waiting for the helper to attach…"
                    readiness = Self.waitForDebugger { attached in
                        guard attached else {
                            finish("The helper did not attach within 90 seconds. "
                                   + "Check that LocalDevVPN is connected, then try again.")
                            return
                        }
                        // Debugger attached: claim + detach off-main.
                        DispatchQueue.global(qos: .userInitiated).async {
                            var buf = [CChar](repeating: 0, count: 512)
                            let ok = cbench_jit_claim_region(&buf, 512) != 0
                            let msg = String(cString: buf)
                            Task { @MainActor in
                                finish(ok ? nil
                                       : "Helper attached but claiming the JIT region failed: \(msg)")
                            }
                        }
                    }
                },
                completion: { result in
                    // Replies after we detach, or when attaching failed.
                    switch result {
                    case .success(let response):
                        DBTJITLog.log("jit", "helper: \(response.message)")
                        if !response.success { finish(response.message) }
                    case .failure(let failure):
                        finish(failure.localizedDescription)
                    }
                })
        }
    }

    func resetDDI() {
        busy = true
        error = nil
        status = "Resetting the Developer Disk Image cache…"
        DBTBuiltInJIT.send(.resetDDI) { [weak self] result in
            guard let self else { return }
            busy = false
            prepared = false
            switch result {
            case .success(let response):
                status = response.success ? response.message : nil
                error = response.success ? nil : response.message
            case .failure(let failure):
                status = nil
                error = failure.localizedDescription
            }
        }
    }

    /// External StikDebug fallback (still supported): hand off via
    /// stikjit:// with our script inline; banner re-probes on return.
    func enableViaStikDebug() {
        guard let bundleID = Bundle.main.bundleIdentifier else { return }
        var url = "stikjit://enable-jit?bundle-id=\(bundleID)&pid=\(getpid())"
        if let script = Self.loadScript(),
           let encoded = Self.base64URLEncode(script) {
            url += "&script-data=\(encoded)"
        }
        guard let launchURL = URL(string: url) else { return }
        status = "Opening StikDebug…"
        UIApplication.shared.open(launchURL, options: [:]) { [weak self] ok in
            Task { @MainActor in
                if !ok {
                    self?.error = "StikDebug is not installed. Use the built-in helper above."
                    self?.status = nil
                }
            }
        }
    }

    private func pairingOrError() -> Data? {
        if let reason = DBTBuiltInJIT.unavailableReason {
            error = reason
            return nil
        }
        guard let pairing = try? JITPairingFileStore.data() else {
            error = "Import this device's pairing file first."
            return nil
        }
        return pairing
    }

    static var debuggedFlag: Bool {
        var flags: UInt32 = 0
        let rc = withUnsafeMutableBytes(of: &flags) { buf in
            csops(getpid(), 0 /* CS_OPS_STATUS */, buf.baseAddress, buf.count)
        }
        return rc == 0 && (flags & 0x1000_0000 /* CS_DEBUGGED */) != 0
    }

    private static func waitForDebugger(
        timeout: TimeInterval = 90,
        completion: @escaping (Bool) -> Void) -> Timer {
        let deadline = Date().addingTimeInterval(timeout)
        let timer = Timer(timeInterval: 0.5, repeats: true) { timer in
            if debuggedFlag {
                timer.invalidate()
                completion(true)
            } else if Date() >= deadline {
                timer.invalidate()
                completion(false)
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        return timer
    }

    static var scriptBase64: String? {
        loadScript()?.data(using: .utf8)?.base64EncodedString()
    }

    static func loadScript() -> String? {
        let candidates = [
            Bundle.main.path(forResource: "dbt-jit", ofType: "js"),
            Bundle.main.path(forResource: "dbt-jit", ofType: "js",
                             inDirectory: "Resources"),
        ]
        for case let path? in candidates {
            if let s = try? String(contentsOfFile: path, encoding: .utf8) {
                return s
            }
        }
        return nil
    }

    private static func base64URLEncode(_ s: String) -> String? {
        guard let data = s.data(using: .utf8) else { return nil }
        let b64 = data.base64EncodedString()
            .replacingOccurrences(of: "+", with: "-")
            .replacingOccurrences(of: "/", with: "_")
            .trimmingCharacters(in: CharacterSet(charactersIn: "="))
        return b64.addingPercentEncoding(withAllowedCharacters: .urlQueryAllowed)
    }
}
