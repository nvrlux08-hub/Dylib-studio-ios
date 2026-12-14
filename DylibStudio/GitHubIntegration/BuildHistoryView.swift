import SwiftUI
import DylibStudioCore

/// Build history: the artifacts this device has kept, and — when connected —
/// the remote runs the repository knows about, straight from the Actions API.
struct BuildHistoryView: View {
    @Environment(AppModel.self) private var model
    @State private var remoteRuns: [GitHubModels.WorkflowRun] = []
    @State private var remoteError: String?
    @State private var isLoading = false

    var body: some View {
        List {
            Section("This Device") {
                if model.artifacts.isEmpty {
                    Text("Completed builds will be listed here.")
                        .foregroundStyle(.secondary)
                }
                ForEach(model.artifacts) { artifact in
                    NavigationLink {
                        ArtifactDetailView(artifact: artifact)
                    } label: {
                        VStack(alignment: .leading, spacing: 3) {
                            Text(artifact.outputName).font(.body.weight(.medium))
                            Text(
                                "\(artifact.projectName) · \(artifact.createdAt.formatted(date: .abbreviated, time: .shortened))"
                            )
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        }
                    }
                }
            }

            Section("GitHub Actions") {
                if isLoading {
                    HStack {
                        ProgressView()
                        Text("Loading runs…").foregroundStyle(.secondary)
                    }
                } else if let remoteError {
                    Text(remoteError).font(.footnote).foregroundStyle(.orange)
                } else if remoteRuns.isEmpty {
                    Text("No remote runs found.")
                        .foregroundStyle(.secondary)
                }
                ForEach(remoteRuns) { run in
                    VStack(alignment: .leading, spacing: 3) {
                        HStack {
                            Text(run.displayTitle ?? "Build #\(run.runNumber ?? 0)")
                                .font(.body.weight(.medium))
                            Spacer()
                            Image(systemName: glyph(for: run))
                                .foregroundStyle(color(for: run))
                        }
                        Text(
                            "\(run.headBranch ?? "") · \(run.status ?? "")\(run.conclusion.map { " · \($0)" } ?? "")"
                        )
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    }
                }
            }
        }
        .navigationTitle("Build History")
        .task {
            await loadRemote()
        }
        .refreshable {
            await loadRemote()
        }
        .toolbar {
            ToolbarItem(placement: .topBarTrailing) {
                Button {
                    Task { await loadRemote() }
                } label: {
                    Image(systemName: "arrow.clockwise")
                }
            }
        }
    }

    private func loadRemote() async {
        guard model.account != nil, !model.settings.buildRepository.isEmpty else { return }
        isLoading = true
        remoteError = nil
        do {
            let client = try model.makeClient()
            remoteRuns = try await client.runs(
                owner: model.settings.buildRepositoryOwner,
                repo: model.settings.buildRepository)
        } catch let error as GitHubError {
            remoteError = error.message
        } catch {
            remoteError = error.localizedDescription
        }
        isLoading = false
    }

    private func glyph(for run: GitHubModels.WorkflowRun) -> String {
        if run.succeeded { return "checkmark.circle.fill" }
        if run.isFinished { return "xmark.circle.fill" }
        return "clock.arrow.circlepath"
    }

    private func color(for run: GitHubModels.WorkflowRun) -> Color {
        if run.succeeded { return .green }
        if run.isFinished { return .red }
        return .orange
    }
}
