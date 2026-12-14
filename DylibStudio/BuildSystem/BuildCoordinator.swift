import Foundation
import DylibStudioCore
import Observation

/// Runs one Build Dylib press: the real pipeline against the real GitHub
/// backend, live progress, a cancellable run, and the verified artifact saved
/// on success. Retries re-run the same project with a fresh build id.
@MainActor
@Observable
final class BuildCoordinator {
    enum State: Equatable {
        case idle
        case running
        case success
        case failed(String)
    }

    var state: State = .idle
    var progress = BuildProgress(stage: .validating)
    var remoteSteps: [GitHubModels.WorkflowStep] = []
    var logText = ""
    var receipt: ArtifactReceipt?
    var savedArtifact: StoredArtifact?
    var diagnostics: [CompilerDiagnostic] = []
    var startedAt: Date?

    private var project: Project?
    private var pipeline: BuildPipeline?
    private var task: Task<Void, Never>?

    /// Where the success lands.
    var onArtifactSaved: ((StoredArtifact) -> Void)?

    struct CompilerDiagnostic: Identifiable, Equatable {
        enum Kind { case error, warning }
        var id = UUID()
        var kind: Kind
        var file: String
        var line: Int
        var column: Int
        var message: String

        var label: String { "\(file):\(line):\(column)" }
    }

    var isRunning: Bool { state == .running }

    func start(project: Project, client: GitHubAPIClient, repository: BuildPipeline.Repository) {
        guard !isRunning else { return }
        self.project = project
        state = .running
        receipt = nil
        savedArtifact = nil
        diagnostics = []
        logText = ""
        startedAt = Date()
        progress = BuildProgress(stage: .validating, detail: project.name)

        let pipeline = BuildPipeline(client: client, repository: repository)
        self.pipeline = pipeline

        task = Task { [weak self] in
            guard let self else { return }
            do {
                let receipt = try await pipeline.build(project: project) { [weak self] progress in
                    Task { @MainActor in
                        self?.absorb(progress)
                    }
                }
                self.receipt = receipt
                self.progress = BuildProgress(stage: .finished, detail: receipt.outputName)
                self.logText = receipt.remoteLog
                self.diagnostics = Self.parseDiagnostics(receipt.remoteLog)
                if let model = self.onArtifactSaved {
                    let store = ArtifactStore()
                    model(store.save(receipt: receipt))
                }
                self.state = .success
            } catch let error as BuildPipelineError {
                switch error {
                case .projectInvalid(let problems):
                    self.state = .failed(problems.joined(separator: "\n"))
                case .remoteBuildFailed(let conclusion, let log):
                    self.logText = log
                    self.diagnostics = Self.parseDiagnostics(log)
                    self.state = .failed("The build failed on the runner (\(conclusion)).")
                case .cancelled:
                    self.state = .failed("Build cancelled.")
                case .verificationFailed(let detail):
                    self.state = .failed("The output is not a valid iOS dylib: \(detail)")
                case .timedOut:
                    self.state = .failed("The build timed out.")
                case .payloadFailed(let detail):
                    self.state = .failed("Could not prepare the build: \(detail)")
                case .artifactMissing(let detail):
                    self.state = .failed("The artifact is missing: \(detail)")
                }
            } catch {
                self.state = .failed(error.localizedDescription)
            }
        }
    }

    func cancel() {
        pipeline?.cancel()
    }

    func retry(client: GitHubAPIClient, repository: BuildPipeline.Repository) {
        guard let project else { return }
        start(project: project, client: client, repository: repository)
    }

    private func absorb(_ progress: BuildProgress) {
        self.progress = progress
        self.remoteSteps = progress.remoteSteps
    }

    /// `file:line:col: error: message` as clang prints it.
    static func parseDiagnostics(_ log: String) -> [CompilerDiagnostic] {
        var result: [CompilerDiagnostic] = []
        let pattern = try! NSRegularExpression(
            pattern: #"^(.+?):(\d+):(\d+): (error|warning): (.+)$"#)
        for line in log.split(separator: "\n", omittingEmptySubsequences: false) {
            let text = String(line)
            let range = NSRange(text.startIndex..., in: text)
            guard let match = pattern.firstMatch(in: text, range: range),
                let fileRange = Range(match.range(at: 1), in: text),
                let lineRange = Range(match.range(at: 2), in: text),
                let columnRange = Range(match.range(at: 3), in: text),
                let kindRange = Range(match.range(at: 4), in: text),
                let messageRange = Range(match.range(at: 5), in: text)
            else { continue }
            let kind: CompilerDiagnostic.Kind = text[kindRange] == "error" ? .error : .warning
            result.append(
                CompilerDiagnostic(
                    kind: kind,
                    file: String(text[fileRange]),
                    line: Int(text[lineRange]) ?? 0,
                    column: Int(text[columnRange]) ?? 0,
                    message: String(text[messageRange])
                ))
        }
        return result
    }
}
