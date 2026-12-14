import SwiftUI
import DylibStudioCore

/// First launch: an attractive, resumable walk through the real setup work.
/// Each step runs live and the state persists after every transition, so the
/// wizard survives relaunches, failures and retries.
struct SetupWizardView: View {
    @Environment(AppModel.self) private var model
    @State private var runner: SetupRunner?
    @State private var token = ""

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(spacing: 22) {
                    header
                    progressStrip
                    stepCard
                    if let runner {
                        controls(runner)
                    }
                }
                .padding(20)
            }
            .background(
                LinearGradient(
                    colors: [
                        Theme.accent.opacity(0.14), Color(uiColor: .systemGroupedBackground),
                    ],
                    startPoint: .top, endPoint: .center
                )
                .ignoresSafeArea()
            )
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    if model.setupState.isComplete {
                        Button("Done") { model.showsSetup = false }
                            .fontWeight(.semibold)
                    }
                }
            }
        }
        .onAppear {
            if runner == nil {
                runner = SetupRunner(model: model)
            }
        }
    }

    private var header: some View {
        VStack(spacing: 10) {
            Image(systemName: "hammer.circle.fill")
                .font(.system(size: 58))
                .foregroundStyle(Theme.accent.gradient)
                .padding(.top, 12)
            Text("Dylib Studio")
                .font(.largeTitle.bold())
            Text("Real iOS dynamic libraries, compiled on a macOS build service and delivered to this device.")
                .font(.subheadline)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
                .padding(.horizontal, 8)
        }
    }

    private var progressStrip: some View {
        HStack(spacing: 8) {
            ForEach(SetupStepID.allCases) { step in
                Capsule()
                    .fill(color(for: step))
                    .frame(height: 5)
            }
        }
        .padding(.horizontal, 8)
    }

    private func color(for step: SetupStepID) -> Color {
        switch model.setupState.status(of: step) {
        case .done: Theme.accent
        case .running: Theme.accent.opacity(0.5)
        case .failed: .orange
        case .pending: Color.secondary.opacity(0.22)
        }
    }

    private var stepCard: some View {
        let step = model.setupState.resumeStep
        return Card {
            VStack(alignment: .leading, spacing: 14) {
                HStack(spacing: 14) {
                    Image(systemName: step.systemImage)
                        .font(.title2.weight(.semibold))
                        .foregroundStyle(.white)
                        .frame(width: 48, height: 48)
                        .background(Theme.accent.gradient, in: RoundedRectangle(cornerRadius: 13, style: .continuous))
                    VStack(alignment: .leading, spacing: 3) {
                        Text(step.title)
                            .font(.headline)
                        Text(step.detail)
                            .font(.footnote)
                            .foregroundStyle(.secondary)
                    }
                }
                Divider()

                ForEach(SetupStepID.allCases) { candidate in
                    HStack(spacing: 10) {
                        Image(systemName: glyph(for: candidate))
                            .font(.caption)
                            .foregroundStyle(color(for: candidate))
                        Text(candidate.title)
                            .font(.caption)
                            .foregroundStyle(candidate == step ? .primary : .secondary)
                        Spacer()
                        if case .failed = model.setupState.status(of: candidate) {
                            Text(model.setupState.steps[candidate.rawValue]?.note ?? "")
                                .font(.caption2)
                                .foregroundStyle(.orange)
                                .lineLimit(1)
                        }
                    }
                }

                if model.setupState.resumeStep == .connectGitHub && model.account == nil {
                    Divider()
                    VStack(alignment: .leading, spacing: 8) {
                        Text("GitHub Personal Access Token")
                            .font(.caption.weight(.semibold))
                        SecureField("ghp_… or github_pat_…", text: $token)
                            .textFieldStyle(.roundedBorder)
                            .textInputAutocapitalization(.never)
                            .autocorrectionDisabled()
                        Link(
                            "Create a fine-grained token with Contents and Actions access",
                            destination: URL(string: "https://github.com/settings/personal-access-tokens/new")!
                        )
                        .font(.caption2)
                    }
                }

                if let runner, !runner.stepNote.isEmpty {
                    Label(runner.stepNote, systemImage: "info.circle")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                if let runner, let error = runner.errorText {
                    Label(error, systemImage: "exclamationmark.triangle.fill")
                        .font(.caption)
                        .foregroundStyle(.orange)
                }
            }
        }
    }

    private func glyph(for step: SetupStepID) -> String {
        switch model.setupState.status(of: step) {
        case .done: "checkmark.circle.fill"
        case .running: "arrow.triangle.2.circlepath.circle.fill"
        case .failed: "exclamationmark.circle.fill"
        case .pending: "circle"
        }
    }

    @ViewBuilder
    private func controls(_ runner: SetupRunner) -> some View {
        let step = model.setupState.resumeStep
        VStack(spacing: 12) {
            if model.setupState.isComplete {
                Button {
                    model.showsSetup = false
                } label: {
                    Label("Open Dylib Studio", systemImage: "arrow.right.circle.fill")
                        .font(.headline)
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 14)
                }
                .buttonStyle(.plain)
                .foregroundStyle(.white)
                .background(Theme.accent, in: RoundedRectangle(cornerRadius: 16, style: .continuous))
            } else {
                Button {
                    Task { await runner.run(step: step, token: token) }
                } label: {
                    Group {
                        if runner.isWorking {
                            ProgressView()
                        } else {
                            Label(
                                runner.errorText == nil ? continueTitle(for: step) : "Retry",
                                systemImage: runner.errorText == nil ? "play.fill" : "arrow.clockwise"
                            )
                        }
                    }
                    .font(.headline)
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 14)
                }
                .buttonStyle(.plain)
                .foregroundStyle(.white)
                .background(Theme.accent, in: RoundedRectangle(cornerRadius: 16, style: .continuous))
                .disabled(runner.isWorking)
            }

            if step != .welcome && step != .finished {
                Button("Skip for now") {
                    model.showsSetup = false
                }
                .font(.footnote)
                .foregroundStyle(.secondary)
            }
        }
    }

    private func continueTitle(for step: SetupStepID) -> String {
        switch step {
        case .welcome: "Begin Setup"
        case .finished: "Finish"
        default: "Continue"
        }
    }
}
