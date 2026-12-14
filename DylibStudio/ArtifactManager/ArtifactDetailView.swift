import SwiftUI
import DylibStudioCore

/// One artifact in full: the verified Mach-O facts, the runner's report, the
/// log, and the ways to get the dylib off the device.
struct ArtifactDetailView: View {
    @Environment(AppModel.self) private var model
    let artifact: StoredArtifact

    @State private var showLog = false

    var body: some View {
        List {
            Section("Artifact") {
                LabeledContent("File", value: artifact.outputName)
                LabeledContent("Project", value: artifact.projectName)
                LabeledContent("Size", value: artifact.sizeBytes.byteCountText)
                LabeledContent("Created", value: artifact.createdAt.formatted(date: .abbreviated, time: .shortened))
                LabeledContent("Build id", value: artifact.buildId)
                if let runURL = artifact.runURL, let url = URL(string: runURL) {
                    Link("Open the GitHub Actions run", destination: url)
                }
            }

            Section("Mach-O Verification") {
                Label("Verified: genuine arm64 dynamic library", systemImage: "checkmark.seal.fill")
                    .foregroundStyle(.green)
                LabeledContent("Platform", value: artifact.platformLabel ?? "iOS")
                LabeledContent("Minimum OS", value: artifact.minimumOS ?? "—")
                if let installName = artifact.installName {
                    LabeledContent("Install name", value: installName)
                }
                LabeledContent("Architecture", value: artifact.architecture)
            }

            Section("Toolchain") {
                LabeledContent("SDK", value: "iOS \(artifact.sdkVersion)")
                LabeledContent("Deployment target", value: artifact.deploymentTarget)
                LabeledContent("Configuration", value: artifact.configuration)
                if !artifact.compilerVersion.isEmpty {
                    LabeledContent("Compiler", value: artifact.compilerVersion)
                }
                LabeledContent(
                    "Duration",
                    value: artifact.totalDuration.durationText)
                if !artifact.signingInfo.isEmpty {
                    LabeledContent("Signing", value: artifact.signingInfo)
                }
            }

            if !artifact.linkedLibraries.isEmpty {
                Section("Linked Libraries") {
                    ForEach(artifact.linkedLibraries, id: \.self) { library in
                        Text(library)
                            .font(.footnote.monospaced())
                    }
                }
            }

            Section {
                Button {
                    showLog = true
                } label: {
                    Label("Build Log", systemImage: "terminal")
                }
            }

            Section {
                ShareLink(
                    item: model.artifactStore.dylibURL(for: artifact),
                    preview: SharePreview(artifact.outputName, image: Image(systemName: "shippingbox"))
                ) {
                    Label("Share the dylib", systemImage: "square.and.arrow.up")
                }

                Button(role: .destructive) {
                    model.artifactStore.delete(artifact)
                    model.reloadArtifacts()
                } label: {
                    Label("Delete Artifact", systemImage: "trash")
                }
            }
        }
        .navigationTitle(artifact.outputName)
        .navigationBarTitleDisplayMode(.inline)
        .sheet(isPresented: $showLog) {
            NavigationStack {
                ScrollView {
                    Text(model.artifactStore.logText(for: artifact))
                        .font(Theme.codeFontSwiftUI)
                        .textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(12)
                }
                .navigationTitle("Build Log")
                .navigationBarTitleDisplayMode(.inline)
                .toolbar {
                    ToolbarItem(placement: .confirmationAction) {
                        Button("Done") { showLog = false }
                    }
                }
            }
        }
    }
}
