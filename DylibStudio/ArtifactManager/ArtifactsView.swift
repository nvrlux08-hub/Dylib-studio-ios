import SwiftUI
import DylibStudioCore

/// The artifact manager: every verified dylib this device has received, with
/// its facts at a glance and a path to inspect, share or remove it.
struct ArtifactsView: View {
    @Environment(AppModel.self) private var model
    @State private var compareSelection: Set<String> = []

    var body: some View {
        NavigationStack {
            Group {
                if model.artifacts.isEmpty {
                    ContentUnavailableView {
                        Label("No Artifacts", systemImage: "shippingbox")
                    } description: {
                        Text("Every verified build lands here with its metadata and log.")
                    }
                } else {
                    List {
                        ForEach(model.artifacts) { artifact in
                            NavigationLink {
                                ArtifactDetailView(artifact: artifact)
                            } label: {
                                row(artifact)
                            }
                            .swipeActions {
                                Button(role: .destructive) {
                                    model.artifactStore.delete(artifact)
                                    model.reloadArtifacts()
                                } label: {
                                    Label("Delete", systemImage: "trash")
                                }
                            }
                        }
                    }
                    .listStyle(.insetGrouped)
                }
            }
            .navigationTitle("Artifacts")
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    Menu {
                        ForEach(model.artifacts) { artifact in
                            Button {
                                if compareSelection.contains(artifact.buildId) {
                                    compareSelection.remove(artifact.buildId)
                                } else {
                                    compareSelection.insert(artifact.buildId)
                                    if compareSelection.count > 2 {
                                        compareSelection.removeFirst(compareSelection.count - 2)
                                    }
                                }
                            } label: {
                                Label(
                                    artifact.outputName,
                                    systemImage: compareSelection.contains(artifact.buildId)
                                        ? "checkmark" : "circle")
                            }
                        }
                    } label: {
                        Image(systemName: "arrow.left.arrow.right")
                    }
                    .disabled(model.artifacts.count < 2)
                }
            }
            .safeAreaInset(edge: .bottom) {
                if compareSelection.count == 2, let pair = comparedPair {
                    NavigationLink {
                        ArtifactCompareView(first: pair.0, second: pair.1)
                    } label: {
                        Label("Compare Selected Builds", systemImage: "arrow.left.arrow.right")
                            .font(.subheadline.weight(.semibold))
                            .frame(maxWidth: .infinity)
                            .padding(.vertical, 12)
                            .background(Theme.accent, in: RoundedRectangle(cornerRadius: 14))
                            .foregroundStyle(.white)
                    }
                    .padding(12)
                }
            }
        }
    }

    private var comparedPair: (StoredArtifact, StoredArtifact)? {
        let picked = model.artifacts.filter { compareSelection.contains($0.buildId) }
        guard picked.count == 2 else { return nil }
        return (picked[0], picked[1])
    }

    private func row(_ artifact: StoredArtifact) -> some View {
        HStack(spacing: 12) {
            Image(systemName: "shippingbox.fill")
                .font(.title3)
                .foregroundStyle(.white)
                .frame(width: 42, height: 42)
                .background(Theme.accent.gradient, in: RoundedRectangle(cornerRadius: 10, style: .continuous))
            VStack(alignment: .leading, spacing: 3) {
                Text(artifact.outputName).font(.body.weight(.medium))
                Text(
                    "\(artifact.projectName) · \(artifact.sizeBytes.byteCountText) · arm64"
                )
                .font(.caption)
                .foregroundStyle(.secondary)
            }
            Spacer()
            Text(artifact.createdAt, style: .relative)
                .font(.caption2)
                .foregroundStyle(.secondary)
        }
        .padding(.vertical, 4)
    }
}

/// Side-by-side facts for two builds.
struct ArtifactCompareView: View {
    let first: StoredArtifact
    let second: StoredArtifact

    var body: some View {
        List {
            Section {
                HStack {
                    Text(first.outputName).font(.subheadline.weight(.semibold))
                    Spacer()
                    Text(second.outputName).font(.subheadline.weight(.semibold))
                }
            }
            row("Project", first.projectName, second.projectName)
            row("Built", first.createdAt.formatted(date: .abbreviated, time: .shortened), second.createdAt.formatted(date: .abbreviated, time: .shortened))
            row("Size", first.sizeBytes.byteCountText, second.sizeBytes.byteCountText)
            row("SDK", first.sdkVersion, second.sdkVersion)
            row("Deployment", first.deploymentTarget, second.deploymentTarget)
            row("Configuration", first.configuration, second.configuration)
            row("Compiler", first.compilerVersion, second.compilerVersion)
            row("Install name", first.installName ?? "—", second.installName ?? "—")
            row("Linked", "\(first.linkedLibraries.count) libraries", "\(second.linkedLibraries.count) libraries")
            row("Duration", first.totalDuration.durationText, second.totalDuration.durationText)
        }
        .navigationTitle("Compare")
    }

    private func row(_ title: String, _ left: String, _ right: String) -> some View {
        Section {
            HStack(alignment: .top) {
                Text(left).font(.footnote)
                Spacer()
                Text(right).font(.footnote)
            }
        } header: {
            Text(title)
        }
    }
}
