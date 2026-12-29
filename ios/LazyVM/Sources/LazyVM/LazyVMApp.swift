// LazyVM v0.3 (build 3): Alpine Linux (rdinit=/init) booted in
// LazyDBT system mode on-device. Serial console over the PL011 UART
// model; JIT setup reuses DBTBench's built-in helper flow
// (JITCard/JITCoordinator).
//
// v0.3: boot-speed pass — 1 vCPU is the default (2 vCPU SMP stays
// available but is experimental and boots slower on-device), WFI
// lost-wake fix in the runner, guest init phase timestamps.
// v0.2 added: optional 2-vCPU SMP (virt-lazyvm-smp.dtb, experimental;
// 1 vCPU + virt-lazyvm.dtb stays the default proven boot) and an
// optional virtio-blk root disk. The disk image ships compressed as
// rootdisk.ext4.gz and is inflated once into Documents/rootdisk.ext4;
// after that the Documents copy is the persistent disk (guest writes
// survive reboots) until the user taps Reset disk.
import SwiftUI
import UIKit
import Compression
import CVM

/// Snapshot of vm_stats for the stats card. Kept as plain values so
/// the view never touches the C struct.
struct VMStatsSnapshot: Equatable {
    var stateName = "idle"
    var elapsedS = 0.0
    var bootReadyS = 0.0   // <= 0 until the guest reaches the shell
    var ncpus: Int32 = 0
    var diskAttached = false
    var blocks: UInt64 = 0
    var dispatcher: UInt64 = 0
    var indirect: UInt64 = 0
    var codeUsed: UInt64 = 0
    var codeCacheSize: UInt64 = 0
    var flushes: UInt64 = 0
    var uartBytes: UInt64 = 0
    var pc: UInt64 = 0
    var virtioReqs: UInt64 = 0
    var virtioFlushReqs: UInt64 = 0
    var virtioFlushMs = 0.0
    var virtioSuppressed: UInt64 = 0
    var bcastSent: UInt64 = 0
    var bcastCoalesced: UInt64 = 0
}

@MainActor
final class VMModel: ObservableObject {
    @Published var consoleText = ""
    @Published var stats = VMStatsSnapshot()
    @Published var running = false
    @Published var starting = false
    @Published var input = ""
    /// Config for the NEXT start (toggles lock while running).
    /// Defaults are the proven, fastest boot: 1 vCPU, disk on.
    /// 2 vCPU is opt-in only: experimental and slower to boot.
    @Published var useTwoCPUs = false
    @Published var diskEnabled = true
    @Published var diskStatus = ""

    private var pollTimer: Timer?

    init() {
        consoleText = """
        LazyVM v0.3 (build 3) — Alpine Linux in LazyDBT system mode
        256 MiB RAM · PL011 serial console · rdinit=/init
        Default boot: 1 vCPU + persistent virtio disk (Documents/
        rootdisk.ext4, created from rootdisk.ext4.gz on first start).
        2 vCPU SMP is experimental and boots slower. Enable JIT
        above, then tap Start VM. Boot takes a while on first
        translation; the
        shell prompt looks like:  ~ #

        """
        refreshDiskStatus()
        pollTimer = Timer.scheduledTimer(withTimeInterval: 0.1,
                                         repeats: true) { [weak self] _ in
            Task { @MainActor in self?.poll() }
        }
    }

    private func poll() {
        var buf = [CChar](repeating: 0, count: 65536)
        let n = vm_poll_output(&buf, Int32(buf.count))
        if n > 0 {
            let data = Data(bytes: buf, count: Int(n))
            appendConsole(String(decoding: data, as: UTF8.self))
        }
        var s = vm_stats()
        vm_get_stats(&s)
        let wasRunning = running
        running = s.state == VM_STATE_RUNNING
        if wasRunning != running {
            UIApplication.shared.isIdleTimerDisabled = running
        }
        let stateName: String
        switch Int(s.state) {
        case VM_STATE_RUNNING: stateName = "running"
        case VM_STATE_STOPPED: stateName = "stopped (trap \(s.trap))"
        case VM_STATE_FAILED: stateName = "start failed"
        default: stateName = "idle"
        }
        stats = VMStatsSnapshot(
            stateName: stateName,
            elapsedS: s.elapsed_s,
            bootReadyS: s.boot_ready_s,
            ncpus: s.ncpus,
            diskAttached: s.disk_attached != 0,
            blocks: s.blocks,
            dispatcher: s.dispatcher,
            indirect: s.indirect,
            codeUsed: s.code_used,
            codeCacheSize: s.code_cache_size,
            flushes: s.flushes,
            uartBytes: s.uart_bytes,
            pc: s.pc,
            virtioReqs: s.virtio_reqs,
            virtioFlushReqs: s.virtio_flush_reqs,
            virtioFlushMs: s.virtio_flush_ms,
            virtioSuppressed: s.virtio_suppressed,
            bcastSent: s.bcast_sent,
            bcastCoalesced: s.bcast_coalesced)
    }

    /// Strip ANSI CSI escapes (busybox prompt/colors) and normalize
    /// CR so the plain Text view stays readable. Guest output is
    /// almost all ASCII; lossy UTF-8 decode only affects split
    /// multi-byte sequences at a poll boundary.
    private func appendConsole(_ chunk: String) {
        var s = chunk.replacingOccurrences(of: "\r\n", with: "\n")
                     .replacingOccurrences(of: "\r", with: "\n")
        if let regex = try? NSRegularExpression(
            pattern: "\u{1B}\\[[0-9;?]*[ -/]*[@-~]|\u{1B}[@-Z\\\\-_]") {
            s = regex.stringByReplacingMatches(
                in: s, range: NSRange(s.startIndex..., in: s), withTemplate: "")
        }
        consoleText += s
        // Keep the tail; a boot log + shell session is far under this.
        if consoleText.count > 200_000 {
            consoleText = String(consoleText.suffix(150_000))
        }
    }

    // MARK: - Disk persistence

    nonisolated static var diskURL: URL {
        FileManager.default.urls(for: .documentDirectory,
                                 in: .userDomainMask)[0]
            .appendingPathComponent("rootdisk.ext4")
    }

    func refreshDiskStatus() {
        let url = Self.diskURL
        if let size = (try? FileManager.default
            .attributesOfItem(atPath: url.path))?[.size] as? NSNumber {
            diskStatus = String(
                format: "Disk: %.0f MiB persistent (Documents/rootdisk.ext4)",
                size.doubleValue / 1048576.0)
        } else {
            diskStatus = "Disk: created from rootdisk.ext4.gz on first start"
        }
    }

    /// Delete the persistent disk; the next disk-on start re-inflates
    /// a fresh copy from the bundle. Refused while the guest runs —
    /// the C side has the file open as the virtio-blk backing store.
    func resetDisk() {
        guard !running, !starting else { return }
        do {
            try FileManager.default.removeItem(at: Self.diskURL)
            appendConsole("[LazyVM] disk reset — fresh rootdisk.ext4 "
                          + "will be created on next start\n")
        } catch {
            appendConsole("[LazyVM] disk reset: nothing to delete "
                          + "(\(error.localizedDescription))\n")
        }
        refreshDiskStatus()
    }

    struct DiskError: Error, CustomStringConvertible {
        var description: String
        init(_ message: String) { description = message }
    }

    /// Return the persistent disk path, inflating the bundled
    /// rootdisk.ext4.gz into Documents on first use. Runs on a
    /// background queue (file IO + inflate). The inflated image is
    /// written to a .tmp sibling and moved into place only after
    /// size + ext4-magic checks pass, so a killed app mid-inflate
    /// can never leave a truncated disk that looks valid.
    nonisolated static func prepareDisk() throws -> (path: String, note: String?) {
        let dest = diskURL
        let fm = FileManager.default
        if isPlausibleExt4(dest) {
            return (dest.path, nil)
        }
        var note: String?
        if fm.fileExists(atPath: dest.path) {
            try fm.removeItem(at: dest)
            note = "[LazyVM] existing rootdisk.ext4 was empty/corrupt — recreating\n"
        }
        let tmp = dest.appendingPathExtension("tmp")
        try? fm.removeItem(at: tmp)
        defer { try? fm.removeItem(at: tmp) }

        if let gzPath = bundlePath([("rootdisk", "ext4.gz"),
                                    ("rootdisk.ext4", "gz"),
                                    ("rootdisk.ext4.gz", nil)]) {
            let gz = try Data(contentsOf: URL(fileURLWithPath: gzPath))
            let (payload, isize) = try gzipPayload(gz)
            let written = try inflateRawDeflate(payload, to: tmp)
            if isize != 0 && written != UInt64(isize) {
                throw DiskError("inflated disk is \(written) bytes, "
                                + "gzip header says \(isize)")
            }
        } else if let rawPath = bundlePath([("rootdisk", "ext4"),
                                            ("rootdisk.ext4", nil)]) {
            // Uncompressed fallback if the bundle ever ships it raw.
            try fm.copyItem(atPath: rawPath, toPath: tmp.path)
        } else {
            throw DiskError("rootdisk.ext4.gz missing from bundle")
        }
        guard isPlausibleExt4(tmp) else {
            throw DiskError("prepared disk failed ext4 magic check")
        }
        try fm.moveItem(at: tmp, to: dest)
        let size = (try? fm.attributesOfItem(atPath: dest.path))?[.size]
            as? NSNumber
        let mib = (size?.doubleValue ?? 0) / 1048576.0
        return (dest.path,
                (note ?? "")
                + String(format: "[LazyVM] disk ready: %.0f MiB at "
                         + "Documents/rootdisk.ext4 (persistent)\n", mib))
    }

    nonisolated static func bundlePath(
        _ candidates: [(String, String?)]) -> String? {
        for (name, ext) in candidates {
            if let path = Bundle.main.path(forResource: name, ofType: ext) {
                return path
            }
        }
        return nil
    }

    /// ext4 superblock magic 0xEF53 (little-endian bytes 53 EF) at
    /// offset 1024 + 56. Also rejects empty/truncated files.
    nonisolated static func isPlausibleExt4(_ url: URL) -> Bool {
        guard let handle = try? FileHandle(forReadingFrom: url) else {
            return false
        }
        defer { try? handle.close() }
        guard (try? handle.seekToEnd()) ?? 0 > 1_048_576,
              (try? handle.seek(toOffset: 0x438)) != nil,
              let magic = try? handle.read(upToCount: 2),
              magic.count == 2 else {
            return false
        }
        return magic[magic.startIndex] == 0x53
            && magic[magic.startIndex + 1] == 0xEF
    }

    /// Split a single-member gzip file into its raw DEFLATE payload
    /// (RFC 1951) and the ISIZE trailer, parsing the RFC 1952 header
    /// (FEXTRA/FNAME/FCOMMENT/FHCRC). Compression's COMPRESSION_ZLIB
    /// is exactly raw DEFLATE (see compression.h: deflateInit2 with
    /// windowBits -15), so the payload feeds it directly.
    nonisolated static func gzipPayload(
        _ gz: Data) throws -> (payload: Data, isize: UInt32) {
        let b = [UInt8](gz.prefix(4096)) // header lives in the prefix
        guard gz.count > 18, b.count >= 10,
              b[0] == 0x1F, b[1] == 0x8B, b[2] == 8 else {
            throw DiskError("rootdisk.ext4.gz is not a gzip/deflate file")
        }
        let flg = b[3]
        var i = 10 // magic(2) method(1) flags(1) mtime(4) xfl(1) os(1)
        func skipZeroTerminated() throws {
            while i < b.count && b[i] != 0 { i += 1 }
            guard i < b.count else {
                throw DiskError("truncated gzip header")
            }
            i += 1
        }
        if flg & 0x04 != 0 { // FEXTRA
            guard i + 2 <= b.count else {
                throw DiskError("truncated gzip header")
            }
            i += 2 + Int(b[i]) + (Int(b[i + 1]) << 8)
        }
        if flg & 0x08 != 0 { try skipZeroTerminated() } // FNAME
        if flg & 0x10 != 0 { try skipZeroTerminated() } // FCOMMENT
        if flg & 0x02 != 0 { i += 2 }                   // FHCRC
        guard i < gz.count - 8 else {
            throw DiskError("gzip payload is empty")
        }
        let trailer = [UInt8](gz.suffix(8))
        let isize = UInt32(trailer[4]) | UInt32(trailer[5]) << 8
            | UInt32(trailer[6]) << 16 | UInt32(trailer[7]) << 24
        return (gz.subdata(in: i..<(gz.count - 8)), isize)
    }

    /// Stream-inflate a raw DEFLATE payload to a file via the
    /// Compression framework. Returns bytes written.
    nonisolated static func inflateRawDeflate(
        _ payload: Data, to dest: URL) throws -> UInt64 {
        let fm = FileManager.default
        guard fm.createFile(atPath: dest.path, contents: nil) else {
            throw DiskError("cannot create \(dest.lastPathComponent)")
        }
        let handle = try FileHandle(forWritingTo: dest)
        defer { try? handle.close() }

        let stream = UnsafeMutablePointer<compression_stream>
            .allocate(capacity: 1)
        defer { stream.deallocate() }
        guard compression_stream_init(stream, COMPRESSION_STREAM_DECODE,
                                      COMPRESSION_ZLIB)
                == COMPRESSION_STATUS_OK else {
            throw DiskError("compression_stream_init failed")
        }
        defer { compression_stream_destroy(stream) }

        var written: UInt64 = 0
        var dst = [UInt8](repeating: 0, count: 256 * 1024)
        try payload.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
            guard let srcBase = raw.baseAddress else {
                throw DiskError("empty deflate payload")
            }
            stream.pointee.src_ptr =
                srcBase.assumingMemoryBound(to: UInt8.self)
            stream.pointee.src_size = payload.count
            var status = COMPRESSION_STATUS_OK
            repeat {
                var produced = 0
                dst.withUnsafeMutableBufferPointer { buf in
                    guard let dstBase = buf.baseAddress else { return }
                    stream.pointee.dst_ptr = dstBase
                    stream.pointee.dst_size = buf.count
                    status = compression_stream_process(
                        stream,
                        Int32(COMPRESSION_STREAM_FINALIZE.rawValue))
                    produced = buf.count - stream.pointee.dst_size
                }
                if produced > 0 {
                    handle.write(Data(bytes: dst, count: produced))
                    written += UInt64(produced)
                }
                if status == COMPRESSION_STATUS_ERROR {
                    throw DiskError("deflate stream corrupt "
                                    + "(after \(written) bytes)")
                }
                if status == COMPRESSION_STATUS_OK && produced == 0
                    && stream.pointee.src_size == 0 {
                    throw DiskError("deflate stream truncated "
                                    + "(after \(written) bytes)")
                }
            } while status != COMPRESSION_STATUS_END
        }
        return written
    }

    // MARK: - Start / stop / console input

    func start() {
        guard !starting, !running else { return }
        let ncpus: Int32 = useTwoCPUs ? 2 : 1
        let wantDisk = diskEnabled
        // SMP gets its own DTB; never silently boot the 1-CPU DTB
        // with ncpus=2 (or vice versa).
        let dtbCandidates: [(String, String?)] = useTwoCPUs
            ? [("virt-lazyvm-smp", "dtb")]
            : [("virt-lazyvm", "dtb"), ("virt-sh", "dtb")]
        guard let kernel = Bundle.main.path(forResource: "Image", ofType: "gz"),
              let dtb = Self.bundlePath(dtbCandidates),
              let initrd = Self.bundlePath([("initramfs-lazyvm", nil),
                                            ("initramfs-virt", nil)]) else {
            appendConsole("[LazyVM] bundle resources missing (Image.gz / "
                          + (useTwoCPUs ? "virt-lazyvm-smp.dtb"
                                       : "virt-lazyvm.dtb")
                          + " / initramfs-lazyvm) — reinstall LazyVM\n")
            return
        }
        starting = true
        appendConsole("[LazyVM] starting: \(ncpus) vCPU"
                      + (useTwoCPUs ? " (SMP, experimental)" : "")
                      + ", disk \(wantDisk ? "on" : "off")\n")
        DispatchQueue.global(qos: .userInitiated).async {
            var diskPath: String?
            if wantDisk {
                do {
                    let prepared = try Self.prepareDisk()
                    diskPath = prepared.path
                    if let note = prepared.note {
                        Task { @MainActor in self.appendConsole(note) }
                    }
                } catch {
                    Task { @MainActor in
                        self.starting = false
                        self.appendConsole(
                            "[LazyVM] disk setup failed: \(error) — "
                            + "toggle the disk off to boot without it, "
                            + "or Reset disk and retry\n")
                        self.refreshDiskStatus()
                    }
                    return
                }
            }
            var err = [CChar](repeating: 0, count: 512)
            let rc = kernel.withCString { k in
                dtb.withCString { d in
                    initrd.withCString { i in
                        if let diskPath {
                            return diskPath.withCString { disk in
                                vm_start2(k, d, i, disk, ncpus,
                                          &err, Int32(err.count))
                            }
                        }
                        return vm_start2(k, d, i, nil, ncpus,
                                         &err, Int32(err.count))
                    }
                }
            }
            let message = String(cString: err)
            Task { @MainActor in
                self.starting = false
                if rc != 0 {
                    self.appendConsole("[LazyVM] start failed: \(message)\n")
                }
                self.refreshDiskStatus()
                self.poll()
            }
        }
    }

    func stop() {
        DispatchQueue.global(qos: .userInitiated).async {
            vm_stop()
            Task { @MainActor in self.poll() }
        }
    }

    func sendInput() {
        let line = input
        input = ""
        send(line + "\n")
    }

    /// Quick guest sanity check, typed into the shell as-is.
    func runUnameTest() {
        send("uname -a; nproc; free; ls /mnt\n")
    }

    func send(_ text: String) {
        let bytes = Array(text.utf8)
        guard !bytes.isEmpty else { return }
        bytes.withUnsafeBufferPointer { ptr in
            vm_send_input(ptr.baseAddress, Int32(bytes.count))
        }
    }
}

struct ContentView: View {
    @StateObject private var jit = JITCoordinator.shared
    @StateObject private var vm = VMModel()
    @State private var jitExpanded = true
    @State private var confirmResetDisk = false
    @FocusState private var inputFocused: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Text("LazyVM").font(.title2).bold()
                Text("v0.3 (build 3) · Alpine sh · LazyDBT system mode")
                    .font(.footnote).foregroundStyle(.secondary)
                Spacer()
            }
            Text(String(cString: vm_core_status()))
                .font(.caption).foregroundStyle(.secondary)
                .lineLimit(1)

            DisclosureGroup(isExpanded: $jitExpanded) {
                JITCard(jit: jit)
                    .padding(.top, 4)
            } label: {
                Label(jit.jitEnabled ? "JIT enabled" : "JIT setup (required)",
                      systemImage: jit.jitEnabled
                          ? "checkmark.circle.fill" : "exclamationmark.circle")
                    .foregroundStyle(jit.jitEnabled ? .green : .orange)
                    .font(.subheadline)
            }
            .onChange(of: jit.jitEnabled) { enabled in
                if enabled { jitExpanded = false }
            }

            configCard

            HStack(spacing: 10) {
                Button(vm.starting ? "Starting…" : "Start VM") { vm.start() }
                    .buttonStyle(.borderedProminent)
                    .disabled(!jit.jitEnabled || vm.running || vm.starting)
                Button("Stop") { vm.stop() }
                    .buttonStyle(.bordered)
                    .disabled(!vm.running)
                if !jit.jitEnabled {
                    Text("Enable JIT first").font(.footnote)
                        .foregroundStyle(.orange)
                } else if vm.running {
                    Text("Guest running — keep app in foreground")
                        .font(.footnote).foregroundStyle(.secondary)
                }
            }

            statsCard

            ScrollViewReader { proxy in
                ScrollView {
                    Text(vm.consoleText)
                        .font(.system(size: 11, design: .monospaced))
                        .foregroundStyle(Color(red: 0.85, green: 0.95, blue: 0.85))
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .textSelection(.enabled)
                        .padding(8)
                    Color.clear.frame(height: 1).id("consoleBottom")
                }
                .background(Color.black)
                .clipShape(RoundedRectangle(cornerRadius: 10))
                .frame(minHeight: 160)
                .onChange(of: vm.consoleText) { _ in
                    proxy.scrollTo("consoleBottom", anchor: .bottom)
                }
            }

            HStack(spacing: 8) {
                Button("Run uname test") { vm.runUnameTest() }
                    .buttonStyle(.bordered)
                    .disabled(!vm.running)
                Button("^C") { vm.send("\u{03}") }
                    .buttonStyle(.bordered)
                    .disabled(!vm.running)
                Button("^D") { vm.send("\u{04}") }
                    .buttonStyle(.bordered)
                    .disabled(!vm.running)
                Spacer()
                Text("uname -a; nproc; free; ls /mnt")
                    .font(.system(.caption2, design: .monospaced))
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
            }

            HStack(spacing: 8) {
                TextField("shell command, e.g. uname -a", text: $vm.input)
                    .textFieldStyle(.roundedBorder)
                    .font(.system(.body, design: .monospaced))
                    .autocapitalization(.none)
                    .autocorrectionDisabled(true)
                    .focused($inputFocused)
                    .onSubmit { vm.sendInput() }
                Button("Send") { vm.sendInput() }
                    .buttonStyle(.borderedProminent)
                    .disabled(!vm.running)
            }
        }
        .padding()
        .onAppear {
            jit.refresh()
            vm.refreshDiskStatus()
        }
        .confirmationDialog(
            "Reset disk? The persistent rootdisk.ext4 is deleted and "
            + "recreated fresh on next start. Guest files on it are lost.",
            isPresented: $confirmResetDisk, titleVisibility: .visible) {
            Button("Reset disk", role: .destructive) { vm.resetDisk() }
            Button("Cancel", role: .cancel) {}
        }
    }

    /// Next-boot config: 1 vCPU (default, proven, fastest boot) vs
    /// 2 vCPU SMP (experimental, slower boot), virtio disk on/off,
    /// disk reset. Locked while the guest runs so the toggles always
    /// describe the next start.
    private var configCard: some View {
        VStack(alignment: .leading, spacing: 6) {
            Toggle(isOn: $vm.useTwoCPUs) {
                Text("2 vCPU (experimental, slower boot)")
                    .font(.subheadline)
            }
            HStack(spacing: 16) {
                Toggle(isOn: $vm.diskEnabled) {
                    Text("virtio disk").font(.subheadline)
                }
                .fixedSize()
                Spacer()
                Button("Reset disk", role: .destructive) {
                    confirmResetDisk = true
                }
                .font(.subheadline)
                .disabled(vm.running || vm.starting)
            }
            Text(vm.useTwoCPUs
                 ? "SMP is experimental and boots slower — if it hangs, Stop and boot 1 vCPU."
                 : "1 vCPU is the default proven boot; 2 vCPU SMP is experimental and slower to boot.")
                .font(.caption)
                .foregroundStyle(vm.useTwoCPUs ? .orange : .secondary)
            Text(vm.diskStatus)
                .font(.caption).foregroundStyle(.secondary)
        }
        .padding(10)
        .background(Color.secondary.opacity(0.12))
        .clipShape(RoundedRectangle(cornerRadius: 10))
        // Locked while running/starting: toggles describe the next
        // boot, and Reset must not delete the disk under the guest.
        .disabled(vm.running || vm.starting)
    }

    private var statsCard: some View {
        let s = vm.stats
        let cc = String(format: "%.1f/%.0f MiB",
                        Double(s.codeUsed) / 1048576.0,
                        Double(s.codeCacheSize) / 1048576.0)
        let cells: [(String, String)] = [
            ("state", s.stateName),
            ("elapsed", String(format: "%.1fs", s.elapsedS)),
            ("boot→ready", s.bootReadyS > 0
                ? String(format: "%.1fs", s.bootReadyS) : "—"),
            ("vCPUs/disk", s.ncpus > 0
                ? "\(s.ncpus) · \(s.diskAttached ? "disk" : "no disk")"
                : "—"),
            ("blocks", "\(s.blocks)"),
            ("dispatcher", "\(s.dispatcher)"),
            ("indirect", "\(s.indirect)"),
            ("uart", "\(s.uartBytes) B"),
            ("code cache", cc),
            ("flushes", "\(s.flushes)"),
            ("pc", String(format: "0x%llx", s.pc)),
            ("virtio reqs", "\(s.virtioReqs)"),
            ("disk flush", "\(s.virtioFlushReqs) · "
                + String(format: "%.1fms", s.virtioFlushMs)),
            ("vio suppressed", "\(s.virtioSuppressed)"),
            ("bcast sent/coal", "\(s.bcastSent)/\(s.bcastCoalesced)"),
        ]
        return LazyVGrid(
            columns: Array(repeating: GridItem(.flexible(),
                                               alignment: .leading),
                           count: 4),
            alignment: .leading, spacing: 6) {
            ForEach(cells, id: \.0) { label, value in
                VStack(alignment: .leading, spacing: 1) {
                    Text(label)
                        .font(.caption2).foregroundStyle(.secondary)
                    Text(value)
                        .font(.system(.caption, design: .monospaced))
                        .lineLimit(1)
                        .minimumScaleFactor(0.7)
                }
            }
        }
        .padding(10)
        .background(Color.secondary.opacity(0.12))
        .clipShape(RoundedRectangle(cornerRadius: 10))
    }
}

@main
struct LazyVMApp: App {
    var body: some Scene {
        WindowGroup {
            ContentView()
        }
    }
}
