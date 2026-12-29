// SPDX-License-Identifier: GPL-2.0-or-later
// Built-in JIT status card: pairing / LocalDevVPN / JIT, one-tap
// actions. External StikDebug remains as a fallback.
import SwiftUI
import UniformTypeIdentifiers

struct JITCard: View {
    @ObservedObject var jit: JITCoordinator
    @State private var importing = false

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text("JIT (built-in)").font(.headline)
            row(ok: jit.hasPairing,
                text: jit.hasPairing ? "Pairing file imported"
                                     : "No pairing file yet")
            row(ok: jit.vpnConnected,
                text: jit.vpnConnected ? "LocalDevVPN connected"
                    : jit.vpnInstalled ? "LocalDevVPN installed, not connected"
                                       : "LocalDevVPN not installed")
            row(ok: jit.jitEnabled,
                text: jit.jitEnabled ? "JIT enabled" : "JIT not enabled")
            if let reason = jit.unavailableReason {
                Text(reason).font(.footnote).foregroundStyle(.orange)
            }
            if let status = jit.status {
                Text(status).font(.footnote).foregroundStyle(.secondary)
            }
            if let error = jit.error {
                Text(error).font(.footnote).foregroundStyle(.red)
            }
            HStack {
                Button("Import pairing") { importing = true }
                Button(jit.vpnInstalled ? "Open LocalDevVPN"
                                        : "Get LocalDevVPN") {
                    LocalDevVPN.open()
                }
            }
            .buttonStyle(.bordered)
            HStack {
                Button(jit.busy ? "Working…" : "Enable JIT") { jit.enable() }
                    .buttonStyle(.borderedProminent)
                    .disabled(jit.busy || jit.jitEnabled)
                Button("Check setup") { jit.prepare() }
                    .buttonStyle(.bordered)
                    .disabled(jit.busy)
            }
            Button("Use StikDebug instead") { jit.enableViaStikDebug() }
                .font(.footnote)
            Text("Built-in JIT needs iOS 26+, LocalDevVPN connected, and this iPhone's remote pairing file. Install via SideStore and keep app extensions — the helper lives in PlugIns and does not run inside LiveContainer (there, JIT only if externally enabled). LazyVM v0.3 has no interpreter fallback: the VM starts only with JIT on.")
                .font(.caption).foregroundStyle(.secondary)
        }
        .fileImporter(isPresented: $importing,
                      allowedContentTypes: [.data, .propertyList],
                      allowsMultipleSelection: false) { result in
            if case .success(let urls) = result, let url = urls.first {
                jit.importPairingFile(url)
            }
        }
        .onAppear { jit.refresh() }
    }

    private func row(ok: Bool, text: String) -> some View {
        Label(text, systemImage: ok ? "checkmark.circle.fill" : "circle")
            .foregroundStyle(ok ? .green : .secondary)
            .font(.footnote)
    }
}
