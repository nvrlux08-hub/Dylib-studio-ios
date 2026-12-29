import SwiftUI
import UIKit
import CBench

@main
struct DBTBenchApp: App {
    var body: some Scene {
        WindowGroup { ContentView() }
    }
}

struct BenchRow: Identifiable {
    let id: Int
    var name: String
    var title: String
    var work: String
    var suite: Int = 0 // 0 synthetic, 1 realistic (own geomean)
    var native: cbench_result?
    var dbtWarmup: cbench_result?
    var dbt: cbench_result?
    var interp: cbench_result?
    var nativeSamples: [cbench_result] = []
    var dbtSamples: [cbench_result] = []
    var status: String = "not run"
}

@MainActor
final class BenchModel: ObservableObject {
    @Published var rows: [BenchRow] = []
    @Published var running = false
    @Published var jitMessage = "Probing JIT…"
    @Published var jitOK = false
    @Published var coreStatus = ""
    @Published var copied = false

    // Serial queue: pthread_jit_write_protect_np is per-thread, and the
    // DBT code cache must be written/executed from the same thread.
    private let queue = DispatchQueue(label: "com.lazy.arm64dbt.bench.runner")

    init() {
        coreStatus = String(cString: cbench_core_status())
        for i in 0..<Int(cbench_count()) {
            var info = cbench_info()
            cbench_info_at(Int32(i), &info)
            rows.append(BenchRow(
                id: i,
                name: Self.str(info.name),
                title: Self.str(info.title),
                work: Self.str(info.work),
                suite: Int(info.suite)))
        }
        queue.async { [weak self] in
            var buf = [CChar](repeating: 0, count: 512)
            let ok = cbench_jit_available(&buf, 512) != 0
            let msg = String(cString: buf)
            Task { @MainActor in
                self?.jitOK = ok
                self?.jitMessage = msg
            }
        }
    }

    private static func str<T>(_ tuple: T) -> String {
        withUnsafeBytes(of: tuple) { raw in
            String(cString: raw.baseAddress!.assumingMemoryBound(to: CChar.self))
        }
    }

    func reprobeJIT() {
        queue.async { [weak self] in
            var buf = [CChar](repeating: 0, count: 512)
            let ok = cbench_jit_reprobe(&buf, 512) != 0
            let msg = String(cString: buf)
            Task { @MainActor in
                self?.jitOK = ok
                self?.jitMessage = msg
            }
        }
    }

    func runAll() {
        guard !running else { return }
        running = true
        copied = false
        for i in rows.indices {
            rows[i].native = nil; rows[i].dbtWarmup = nil
            rows[i].dbt = nil; rows[i].interp = nil
            rows[i].nativeSamples = []; rows[i].dbtSamples = []
            rows[i].status = "queued"
        }
        let count = rows.count
        queue.async { [weak self] in
            for idx in 0..<count {
                self?.runOne(idx: idx)
            }
            Task { @MainActor in self?.running = false }
        }
    }

    private func setStatus(_ idx: Int, _ s: String) {
        Task { @MainActor in self.rows[idx].status = s }
    }

    private func runOne(idx: Int) {
        // Format v3: n=5 interleaved native/DBT reps (thermal drift
        // cancels), interp n=1. Each DBT call itself runs
        // cold+warm+headline; samples record all three.
        setStatus(idx, "native/DBT x5 interleaved…")
        var r = cbench_result()
        _ = cbench_run(Int32(idx), Int32(CBENCH_NATIVE), &r) // warmup
        let jit = jitOKCached()
        for rep in 1...5 {
            setStatus(idx, "rep \(rep)/5 native…")
            _ = cbench_run(Int32(idx), Int32(CBENCH_NATIVE), &r)
            let native = r
            Task { @MainActor in
                self.rows[idx].nativeSamples.append(native)
                self.rows[idx].native = native
            }
            if jit {
                setStatus(idx, "rep \(rep)/5 DBT cold/warm…")
                var d = cbench_result()
                _ = cbench_run(Int32(idx), Int32(CBENCH_DBT), &d)
                let dbt = d
                Task { @MainActor in
                    self.rows[idx].dbtSamples.append(dbt)
                    self.rows[idx].dbt = dbt
                }
            }
        }
        setStatus(idx, "interpreter (slow)…")
        var ip = cbench_result()
        _ = cbench_run(Int32(idx), Int32(CBENCH_INTERP), &ip)
        let interp = ip
        Task { @MainActor in
            self.rows[idx].interp = interp
            self.rows[idx].status = "done"
        }
    }

    private func jitOKCached() -> Bool {
        var buf = [CChar](repeating: 0, count: 512)
        return cbench_jit_available(&buf, 512) != 0
    }

    private func summary(_ vals: [Double]) -> (median: Double, min: Double, variance: Double) {
        guard !vals.isEmpty else { return (0, 0, 0) }
        let sorted = vals.sorted()
        let median = sorted.count % 2 == 1
            ? sorted[sorted.count / 2]
            : (sorted[sorted.count / 2 - 1] + sorted[sorted.count / 2]) / 2
        let mean = vals.reduce(0, +) / Double(vals.count)
        let variance = vals.reduce(0) { $0 + ($1 - mean) * ($1 - mean) }
            / Double(vals.count)
        return (median, sorted[0], variance)
    }

    func resultsText() -> String {
        var s = "LazyDBT benchmark results\n"
        s += "core: \(coreStatus)\n"
        s += "JIT: \(jitMessage)\n"
        s += "device: \(UIDevice.current.model), iOS \(UIDevice.current.systemVersion)\n"
        s += "runs: n=5 order=interleaved seed=42\n"
        s += "timing: mach_absolute_time; dbt cold = fresh ctx incl translation, dbt warm = cached blocks execution only, dbt = 2nd fresh-ctx run (build-4 comparable); interp n=1; ratios use medians\n\n"
        for row in rows {
            s += "\(row.name) (\(row.work))\n"
            for (i, n) in row.nativeSamples.enumerated() {
                s += "  native[\(i + 1)]: \(fmt(n))\n"
            }
            if row.nativeSamples.isEmpty {
                s += "  native: \(fmt(row.native))\n"
            } else {
                let sm = summary(row.nativeSamples.filter { $0.ok != 0 }.map { $0.ms })
                s += String(format: "  native summary: n=%d median=%.2f min=%.2f variance=%.4f\n",
                            row.nativeSamples.count, sm.median, sm.min, sm.variance)
            }
            for (i, d) in row.dbtSamples.enumerated() {
                if d.ok != 0 {
                    s += String(format: "  dbt cold[%d]: %.2f ms checksum OK (%016llx)  translation: %.3f ms\n", i + 1, d.ms_cold, d.checksum, d.translation_ms)
                    s += String(format: "  dbt warm[%d]: %.2f ms checksum OK (%016llx)\n", i + 1, d.ms_warm, d.checksum)
                    s += String(format: "  dbt[%d]: %.2f ms checksum OK (%016llx)\n", i + 1, d.ms, d.checksum)
                } else {
                    s += "  dbt[\(i + 1)]: \(fmt(d))\n"
                }
            }
            if row.dbtSamples.isEmpty {
                s += "  dbt:    \(fmt(row.dbt))\n"
            } else {
                let okD = row.dbtSamples.filter { $0.ok != 0 }
                let sm = summary(okD.map { $0.ms })
                let smW = summary(okD.map { $0.ms_warm })
                let smC = summary(okD.map { $0.ms_cold })
                s += String(format: "  dbt summary: n=%d median=%.2f min=%.2f variance=%.4f\n",
                            row.dbtSamples.count, sm.median, sm.min, sm.variance)
                s += String(format: "  dbt cold summary: n=%d median=%.2f min=%.2f variance=%.4f\n",
                            row.dbtSamples.count, smC.median, smC.min, smC.variance)
                s += String(format: "  dbt warm summary: n=%d median=%.2f min=%.2f variance=%.4f\n",
                            row.dbtSamples.count, smW.median, smW.min, smW.variance)
                let okN = row.nativeSamples.filter { $0.ok != 0 }
                if !okN.isEmpty, !okD.isEmpty {
                    let nm = summary(okN.map { $0.ms }).median
                    if nm > 0 {
                        s += String(format: "  dbt/native=%.2fx (medians)\n", sm.median / nm)
                    }
                }
            }
            s += "  interp: \(fmt(row.interp))\n"
            if let d = row.dbt {
                s += "  dbt stats: blocks=\(d.blocks) dispatcher=\(d.dispatcher_entries) "
                s += "chain_patches=\(d.chain_patches) "
                s += "indirect_misses=\(d.indirect_exits) host/guest_insns="
                s += d.guest_insns_live > 0
                    ? String(format: "%.3f", Double(d.host_insns_live) / Double(d.guest_insns_live))
                    : "n/a"
                s += "\n"
                s += "  profile: helper_calls=\(d.indirect_exits + d.mem_slow_exits) "
                s += "spills=\(d.spill_loads_emitted + d.spill_stores_emitted) "
                s += "spill_loads=\(d.spill_loads_emitted) spill_stores=\(d.spill_stores_emitted) "
                s += "dispatcher_exits=\(d.dispatcher_entries) "
                s += "memory_checks=\(d.mem_checks_emitted + d.smc_checks_emitted) "
                s += "bounds_checks=\(d.mem_checks_emitted) smc_checks=\(d.smc_checks_emitted) "
                s += "mem_proven=\(d.mem_proven_emitted) mem_slow=\(d.mem_slow_exits) "
                s += "retranslations=\(d.reopt_blocks) flushes=\(d.code_cache_flushes) "
                s += "invalidations=\(d.invalidations) "
                s += "host_insns_generated=\(d.host_insns_emitted) "
                s += "pic_installs=\(d.pic_installs) pic_demotions=\(d.pic_demotions) "
                s += "pic_misses=\(d.pic_misses) idiom_blocks=\(d.idiom_blocks) leaf_blocks=\(d.leaf_blocks)\n"
            }
        }
        // Suite geomeans (medians). Geomean-8 is the frozen headline
        // (original eight only); realistic six report separately and
        // are never folded into it. n/a unless every bench in the
        // set has ok native+DBT medians.
        let eight = ["fib_iter", "fib_rec", "sieve", "memcpy",
                     "matmul", "vm", "crc32", "qsort"]
        s += geomeanLine("geomean-8", rows.filter { eight.contains($0.name) },
                         "original eight, medians")
        s += geomeanLine("geomean-realistic",
                         rows.filter { $0.suite == 1 },
                         "realistic six, medians")
        s += geomeanLine("geomean-all", rows, "all benches, medians")
        return s
    }

    private func geomeanLine(_ label: String, _ set: [BenchRow],
                             _ note: String) -> String {
        var logSum = 0.0
        for row in set {
            let okN = row.nativeSamples.filter { $0.ok != 0 }
            let okD = row.dbtSamples.filter { $0.ok != 0 }
            guard !okN.isEmpty, !okD.isEmpty else {
                return "\(label) dbt/native: n/a (incomplete or FAILED; \(note))\n"
            }
            let nm = summary(okN.map { $0.ms }).median
            let dm = summary(okD.map { $0.ms }).median
            guard nm > 0, dm > 0 else {
                return "\(label) dbt/native: n/a (incomplete or FAILED; \(note))\n"
            }
            logSum += log(dm / nm)
        }
        guard !set.isEmpty else {
            return "\(label) dbt/native: n/a (incomplete or FAILED; \(note))\n"
        }
        return String(format: "%@ dbt/native: %.4fx (%@)\n",
                      label, exp(logSum / Double(set.count)), note)
    }

    private func fmt(_ r: cbench_result?) -> String {
        guard let r else { return "—" }
        if r.trap == -2 { return "JIT unavailable" }
        if r.ok == 0 {
            return String(format: "FAILED trap=%d pc=0x%llx insn=0x%x checksum=%016llx",
                          r.trap, r.trap_pc, r.trap_insn, r.checksum)
        }
        return String(format: "%.2f ms checksum OK (%016llx)", r.ms, r.checksum)
    }
}

struct ContentView: View {
    @StateObject private var model = BenchModel()
    @StateObject private var jit = JITCoordinator.shared
    @Environment(\.scenePhase) private var scenePhase

    var body: some View {
        NavigationStack {
            List {
                Section {
                    Label(model.jitMessage,
                          systemImage: model.jitOK ? "checkmark.circle.fill" : "exclamationmark.triangle.fill")
                        .foregroundStyle(model.jitOK ? .green : .orange)
                        .font(.footnote)
                    Text("Core: \(model.coreStatus)")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                    if !model.jitOK {
                        Text("DBT needs JIT. Use the built-in JIT card below (pairing file + LocalDevVPN, no relaunch), or StikDebug. Native + interpreter still run without JIT.")
                            .font(.footnote)
                    }
                    Button(model.running ? "Running… (interpreter is slow)" : "Run All") {
                        model.runAll()
                    }
                    .disabled(model.running)
                    .buttonStyle(.borderedProminent)
                    Button(model.copied ? "Copied ✓" : "Copy Results") {
                        UIPasteboard.general.string = model.resultsText()
                        model.copied = true
                    }
                    .disabled(model.running)
                }
                Section {
                    JITCard(jit: jit)
                }
                Section("Synthetic — native vs DBT vs interpreter (geomean-8 + coremark)") {
                    ForEach(model.rows.filter { $0.suite == 0 }) { row in
                        VStack(alignment: .leading, spacing: 3) {
                            Text(row.title).font(.headline)
                            Text("\(row.name) · \(row.work) · \(row.status)")
                                .font(.caption).foregroundStyle(.secondary)
                            Text(line(row))
                                .font(.system(.footnote, design: .monospaced))
                        }
                        .padding(.vertical, 2)
                    }
                }
                Section("Realistic — own geomean, never in geomean-8") {
                    ForEach(model.rows.filter { $0.suite == 1 }) { row in
                        VStack(alignment: .leading, spacing: 3) {
                            Text(row.title).font(.headline)
                            Text("\(row.name) · \(row.work) · \(row.status)")
                                .font(.caption).foregroundStyle(.secondary)
                            Text(line(row))
                                .font(.system(.footnote, design: .monospaced))
                        }
                        .padding(.vertical, 2)
                    }
                }
                Section {
                    Text("Same guest ARM64 code for DBT + interpreter; native is the identical C compiled for iOS. Checksums must match across all three or the row shows FAILED. Copy Results has DBT cold (fresh, incl. translation), warm (cached blocks), headline 2nd fresh run, translation time and profile counters.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
            }
            .navigationTitle("DBT Bench")
        }
        .onChange(of: scenePhase) { _, phase in
            if phase == .active {
                jit.refresh()
                model.reprobeJIT()
            }
        }
        .onChange(of: jit.jitGeneration) { _, _ in
            model.reprobeJIT()
        }
        .onOpenURL { _ in
            // Return from LocalDevVPN (dbtbench://): refresh status.
            jit.refresh()
            model.reprobeJIT()
        }
    }

    private func line(_ row: BenchRow) -> String {
        func ms(_ r: cbench_result?) -> String {
            guard let r else { return "—" }
            if r.trap == -2 { return "no JIT" }
            if r.ok == 0 { return "FAIL" }
            return String(format: "%.1fms", r.ms)
        }
        var s = "nat \(ms(row.native))  dbt \(ms(row.dbt))  int \(ms(row.interp))"
        if let n = row.native, let d = row.dbt, n.ok != 0, d.ok != 0, n.ms > 0 {
            s += String(format: "  dbt/nat %.2fx", d.ms / n.ms)
        }
        if let d = row.dbt, let ip = row.interp, d.ok != 0, ip.ok != 0, d.ms > 0 {
            s += String(format: "  int/dbt %.1fx", ip.ms / d.ms)
        }
        return s
    }
}
