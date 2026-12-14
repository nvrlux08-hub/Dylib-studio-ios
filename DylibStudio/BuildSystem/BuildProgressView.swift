import SwiftUI
import DylibStudioCore

/// The Build Dylib flow: one prominent button, then real stages from the real
/// pipeline — validate, upload, remote compile and link on the macOS runner,
/// artifact retrieval, Mach-O verification — with compiler output, tappable
/// errors, duration and artifact facts, plus cancel and retry.
struct BuildProgressView: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    @State private var coordinator = BuildCoordinator()

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(spacing: 16) {
                    switch coordinator.state {
                    case .idle:
                        idleBody
                    case .running:
                        runningBody
                    case .success:
                        successBody
                    case .failed(let message):
                        failedBody(message)
                    }
                }
                .padding(16)
            }
            .background(Color(uiColor: .systemGroupedBackground))
            .navigationTitle("Build Dylib")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Close") {
                        coordinator.cancel()
                        dismiss()
                    }
                }
            }
            .onAppear {
                coordinator.onArtifactSaved = { _ in
                    model.reloadArtifacts()
                }
                if coordinator.state == .idle, let project = model.openProject {
                    start(project)
                }
            }
        }
    }

    private var currentProject: Project? {
        model.openProject
    }

    private func start(_ project: Project) {
        guard let client = try? model.makeClient() else {
            coordinator.state = .failed("GitHub is not connected. Open Settings to sign in.")
            return
        }
        let repository = BuildPipeline.Repository(
            owner: model.settings.buildRepositoryOwner.isEmpty
                ? model.account?.login ?? "" : model.settings.buildRepositoryOwner,
            repo: model.settings.buildRepository.isEmpty
                ? "dylibstudio-builds" : model.settings.buildRepository,
            defaultBranch: "main")
        coordinator.start(project: project, client: client, repository: repository)
    }

    // MARK: - Bodies

    private var idleBody: some View {
        Card {
            VStack(spacing: 12) {
                Image(systemName: "hammer.fill").font(.largeTitle)
                Text("Ready to build").font(.headline)
                Text("The project is compiled and linked on the macOS runner with the Apple toolchain, then verified here as a genuine Mach-O dylib.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                buildButton
            }
            .frame(maxWidth: .infinity)
        }
    }

    private var buildButton: some View {
        Button {
            if let project = currentProject { start(project) }
        } label: {
            Label("Build Dylib", systemImage: "hammer.fill")
                .font(.headline)
                .frame(maxWidth: .infinity)
                .padding(.vertical, 14)
        }
        .buttonStyle(.plain)
        .foregroundStyle(.white)
        .background(Theme.accent, in: RoundedRectangle(cornerRadius: 16, style: .continuous))
    }

    private var runningBody: some View {
        TimelineView(.periodic(from: .now, by: 1)) { context in
            VStack(spacing: 16) {
                Card {
                    VStack(alignment: .leading, spacing: 14) {
                        HStack {
                            ProgressView()
                            Text(coordinator.progress.stage.title)
                                .font(.headline)
                            Spacer()
                            if let startedAt = coordinator.startedAt {
                                Text(
                                    context.date.durationIntervalSince(startedAt).durationText
                                )
                                .font(.caption.monospacedDigit())
                                .foregroundStyle(.secondary)
                            }
                        }
                    Divider()
                    ForEach(BuildStage.allCases.filter { $0 != .finished }) { stage in
                        StageRow(
                            stage: stage,
                            isCurrent: stage == coordinator.progress.stage,
                            isDone: stage.rank < coordinator.progress.stage.rank,
                            detail: stage == coordinator.progress.stage ? coordinator.progress.detail : ""
                        )
                    }
                }
            }

            if !coordinator.remoteSteps.isEmpty {
                Card {
                    VStack(alignment: .leading, spacing: 10) {
                        Label("macOS Runner", systemImage: "desktopcomputer")
                            .font(.subheadline.weight(.semibold))
                        Divider()
                        ForEach(coordinator.remoteSteps) { step in
                            HStack(spacing: 10) {
                                Image(systemName: step.status == "completed" ? "checkmark.circle.fill" : "circle.dotted")
                                    .foregroundStyle(step.status == "completed" ? .green : .secondary)
                                    .font(.footnote)
                                Text(step.name).font(.caption)
                                Spacer()
                            }
                        }
                    }
                }
            }

            Button("Cancel Build", role: .destructive) {
                coordinator.cancel()
            }
            .font(.body.weight(.semibold))
            }
        }
    }

    private var successBody: some View {
        let artifact = model.artifacts.first
        return VStack(spacing: 16) {
            Card {
                VStack(alignment: .leading, spacing: 12) {
                    Label("Build Succeeded", systemImage: "checkmark.seal.fill")
                        .font(.title3.weight(.semibold))
                        .foregroundStyle(.green)
                    Divider()
                    if let receipt = coordinator.receipt {
                        fact("Output", receipt.outputName)
                        fact("Size", receipt.dylib.count.byteCountText)
                        fact("Architecture", "arm64")
                        fact(
                            "SDK",
                            "\(receipt.report.sdkVersion.isEmpty ? model.settings.runner : "iOS " + receipt.report.sdkVersion)")
                        fact("Deployment target", receipt.settings.deploymentTarget)
                        fact("Configuration", receipt.settings.configuration.displayName)
                        fact(
                            "Duration",
                            receipt.totalDuration.durationText)
                        if !receipt.report.compilerVersion.isEmpty {
                            fact("Compiler", receipt.report.compilerVersion)
                        }
                        if !receipt.report.signingInfo.isEmpty {
                            fact("Signing", receipt.report.signingInfo)
                        }
                    }
                    if let artifact {
                        NavigationLink {
                            ArtifactDetailView(artifact: artifact)
                        } label: {
                            Label("Open in Artifact Manager", systemImage: "shippingbox.fill")
                                .font(.body.weight(.semibold))
                                .frame(maxWidth: .infinity)
                                .padding(.vertical, 12)
                                .background(Theme.accent.opacity(0.14), in: RoundedRectangle(cornerRadius: 12))
                        }
                        .tint(Theme.accent)
                    }
                }
            }

            Card {
                VStack(alignment: .leading, spacing: 10) {
                    Label("Build Output", systemImage: "terminal")
                        .font(.subheadline.weight(.semibold))
                    LogView(text: coordinator.logText)
                        .frame(height: 180)
                }
            }

            buildButton
        }
    }

    private func failedBody(_ message: String) -> some View {
        VStack(spacing: 16) {
            Card {
                VStack(alignment: .leading, spacing: 12) {
                    Label("Build Failed", systemImage: "xmark.seal.fill")
                        .font(.title3.weight(.semibold))
                        .foregroundStyle(.red)
                    Text(message)
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                    if !coordinator.diagnostics.isEmpty {
                        Divider()
                        ForEach(coordinator.diagnostics) { diagnostic in
                            Button {
                                jump(to: diagnostic)
                            } label: {
                                HStack(alignment: .top, spacing: 8) {
                                    Image(
                                        systemName: diagnostic.kind == .error
                                            ? "xmark.circle.fill" : "exclamationmark.triangle.fill"
                                    )
                                    .foregroundStyle(diagnostic.kind == .error ? .red : .orange)
                                    VStack(alignment: .leading, spacing: 2) {
                                        Text(diagnostic.message)
                                            .font(.caption)
                                            .foregroundStyle(.primary)
                                            .multilineTextAlignment(.leading)
                                        Text(diagnostic.label)
                                            .font(.caption2.monospaced())
                                            .foregroundStyle(.secondary)
                                    }
                                    Spacer()
                                }
                            }
                            .buttonStyle(.plain)
                        }
                    }
                }
            }

            Card {
                VStack(alignment: .leading, spacing: 10) {
                    Label("Compiler Output", systemImage: "terminal")
                        .font(.subheadline.weight(.semibold))
                    LogView(text: coordinator.logText)
                        .frame(height: 180)
                }
            }

            HStack(spacing: 12) {
                Button {
                    if let project = currentProject { start(project) }
                } label: {
                    Label("Retry Build", systemImage: "arrow.clockwise")
                        .font(.headline)
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 14)
                }
                .buttonStyle(.plain)
                .foregroundStyle(.white)
                .background(Theme.accent, in: RoundedRectangle(cornerRadius: 16, style: .continuous))
            }
        }
    }

    private func fact(_ title: String, _ value: String) -> some View {
        HStack {
            Text(title).font(.footnote).foregroundStyle(.secondary)
            Spacer()
            Text(value).font(.footnote.weight(.medium))
        }
    }

    private func jump(to diagnostic: BuildCoordinator.CompilerDiagnostic) {
        guard let project = currentProject else { return }
        let fileName = URL(fileURLWithPath: diagnostic.file).lastPathComponent
        if let file = project.files.first(where: { $0.name == fileName }) {
            NotificationCenter.default.post(
                name: .dylibStudioFocusEditor, object: nil,
                userInfo: ["projectID": project.id, "fileID": file.id, "line": diagnostic.line])
        }
    }
}

extension BuildStage {
    /// Order for progress rendering.
    var rank: Int {
        switch self {
        case .validating: 0
        case .checkingSources: 1
        case .resolvingDependencies: 2
        case .preparingConfiguration: 3
        case .uploading: 4
        case .queued: 5
        case .compiling: 6
        case .linking: 7
        case .inspecting: 8
        case .downloading: 9
        case .verifying: 10
        case .saving: 11
        case .finished: 12
        }
    }
}

extension Date {
    func durationIntervalSince(_ other: Date) -> TimeInterval {
        max(0, timeIntervalSince(other))
    }
}
