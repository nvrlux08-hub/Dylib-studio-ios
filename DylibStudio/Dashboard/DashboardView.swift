import SwiftUI
import DylibStudioCore

/// Home: the Build environment at a glance, one prominent path to a new
/// project, recent work, the last build, and the build history entry point.
struct DashboardView: View {
    @Environment(AppModel.self) private var model
    @State private var buildCoordinator = BuildCoordinator()
    @State private var showsHistory = false

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(spacing: 18) {
                    buildButton
                    statusCard
                    lastBuildCard
                    recentProjectsCard
                    quickActions
                }
                .padding(.horizontal, 16)
                .padding(.bottom, 32)
            }
            .background(Color(uiColor: .systemGroupedBackground))
            .navigationTitle("Dylib Studio")
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    NavigationLink {
                        BuildHistoryView()
                    } label: {
                        Image(systemName: "clock.arrow.circlepath")
                    }
                    .accessibilityLabel("Build History")
                }
            }
        }
    }

    // MARK: - The prominent button

    private var buildButton: some View {
        Button {
            model.showsNewProject = true
        } label: {
            HStack(spacing: 12) {
                Image(systemName: "hammer.fill")
                    .font(.title3.weight(.semibold))
                VStack(alignment: .leading, spacing: 1) {
                    Text("Build a Dylib")
                        .font(.headline)
                    Text("Create a project and compile it on the macOS runner")
                        .font(.caption)
                        .opacity(0.85)
                }
                Spacer()
                Image(systemName: "chevron.right")
                    .font(.caption.weight(.bold))
                    .opacity(0.7)
            }
            .foregroundStyle(.white)
            .padding(.horizontal, 20)
            .padding(.vertical, 16)
            .background(
                LinearGradient(
                    colors: [Theme.accent, Theme.accent.opacity(0.75)],
                    startPoint: .topLeading, endPoint: .bottomTrailing),
                in: RoundedRectangle(cornerRadius: 20, style: .continuous)
            )
        }
        .buttonStyle(.plain)
    }

    // MARK: - Cards

    private var statusCard: some View {
        Card {
            VStack(alignment: .leading, spacing: 12) {
                Label("Build Environment", systemImage: "server.rack")
                    .font(.subheadline.weight(.semibold))
                Divider()
                statusRow(
                    "Setup", model.setupState.isComplete ? "Ready" : "Incomplete",
                    ok: model.setupState.isComplete)
                statusRow(
                    "GitHub",
                    model.account.map { "Connected as \($0.login)" } ?? "Not connected",
                    ok: model.account != nil)
                statusRow(
                    "Runner", model.settings.runner,
                    ok: model.setupState.status(of: .verifyToolchain) == .done)
                if let xcode = model.setupState.xcodeVersion, !xcode.isEmpty {
                    statusRow("Xcode", xcode, ok: true)
                }
                if let sdk = model.setupState.sdkVersions.first {
                    statusRow("iOS SDK", sdk, ok: true)
                }
                if let compiler = model.setupState.compilerVersion, !compiler.isEmpty {
                    statusRow("Compiler", compiler, ok: true)
                }
            }
        }
    }

    private func statusRow(_ title: String, _ value: String, ok: Bool) -> some View {
        HStack {
            Image(systemName: ok ? "checkmark.circle.fill" : "exclamationmark.circle.fill")
                .foregroundStyle(ok ? .green : .orange)
                .font(.footnote)
            Text(title)
                .font(.footnote)
            Spacer()
            Text(value)
                .font(.footnote.weight(.medium))
                .foregroundStyle(.secondary)
                .lineLimit(1)
        }
    }

    private var lastBuildCard: some View {
        Card {
            VStack(alignment: .leading, spacing: 10) {
                Label("Last Build", systemImage: "shippingbox")
                    .font(.subheadline.weight(.semibold))
                Divider()
                if let artifact = model.artifacts.first {
                    NavigationLink {
                        ArtifactDetailView(artifact: artifact)
                    } label: {
                        HStack(spacing: 12) {
                            Image(systemName: "checkmark.seal.fill")
                                .font(.title2)
                                .foregroundStyle(.green)
                            VStack(alignment: .leading, spacing: 2) {
                                Text(artifact.outputName)
                                    .font(.subheadline.weight(.semibold))
                                    .foregroundStyle(.primary)
                                Text(
                                    "\(artifact.projectName) · \(artifact.sizeBytes.byteCountText) · \(artifact.createdAt.formatted(date: .abbreviated, time: .shortened))"
                                )
                                .font(.caption)
                                .foregroundStyle(.secondary)
                            }
                            Spacer()
                            Image(systemName: "chevron.right")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                    }
                    .buttonStyle(.plain)
                } else {
                    Text("No builds yet. Your first dylib will appear here.")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }
            }
        }
    }

    private var recentProjectsCard: some View {
        Card {
            VStack(alignment: .leading, spacing: 10) {
                HStack {
                    Label("Recent Projects", systemImage: "folder")
                        .font(.subheadline.weight(.semibold))
                    Spacer()
                    NavigationLink("All") { ProjectsView() }
                        .font(.caption.weight(.semibold))
                }
                Divider()
                if model.projects.isEmpty {
                    Text("Create your first project with a C, C++, Objective-C or Swift template.")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                } else {
                    ForEach(model.projects.prefix(3)) { project in
                        NavigationLink {
                            ProjectDetailView(projectID: project.id)
                        } label: {
                            HStack(spacing: 12) {
                                Image(systemName: "chevron.left.forwardslash.chevron.right")
                                    .foregroundStyle(Theme.accent)
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(project.name)
                                        .font(.subheadline.weight(.medium))
                                        .foregroundStyle(.primary)
                                    Text("\(project.language.displayName) · \(project.settings.outputName)")
                                        .font(.caption)
                                        .foregroundStyle(.secondary)
                                }
                                Spacer()
                                Image(systemName: "chevron.right")
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                            }
                            .padding(.vertical, 4)
                        }
                        .buttonStyle(.plain)
                    }
                }
            }
        }
    }

    private var quickActions: some View {
        GlassBar {
            GlassActionButton(symbol: "plus", title: "New") {
                model.showsNewProject = true
            }
            GlassActionButton(symbol: "folder.badge.plus", title: "Import") {
                model.selectedTab = .projects
            }
            GlassActionButton(symbol: "clock.arrow.circlepath", title: "History") {
                showsHistory = true
            }
        }
        .sheet(isPresented: $showsHistory) {
            NavigationStack { BuildHistoryView() }
        }
    }
}

/// A small glass control.
struct GlassActionButton: View {
    let symbol: String
    let title: String
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            VStack(spacing: 4) {
                Image(systemName: symbol)
                    .font(.system(size: 17, weight: .semibold))
                Text(title)
                    .font(.caption2.weight(.medium))
            }
            .frame(maxWidth: .infinity)
            .padding(.vertical, 12)
        }
        .buttonStyle(.plain)
        .foregroundStyle(Theme.accent)
        .glassEffect(.regular.interactive(), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
    }
}
