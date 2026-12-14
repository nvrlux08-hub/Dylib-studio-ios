import Foundation
import DylibStudioCore
import Observation

/// Does the wizard's actual work, one step at a time. Every step is real:
/// filesystem preparation with a verifier self-check, a live GitHub sign-in,
/// repository and workflow provisioning through the API, a toolchain probe
/// build, and a full test dylib build. State persists after every step so the
/// wizard resumes, retries and can be re-run from Settings.
@MainActor
@Observable
final class SetupRunner {
    let model: AppModel

    var isWorking = false
    var stepNote = ""
    var errorText: String?

    init(model: AppModel) {
        self.model = model
    }

    /// Runs the given step (normally `setupState.resumeStep`).
    func run(step: SetupStepID, token: String? = nil) async {
        guard !isWorking else { return }
        isWorking = true
        errorText = nil
        stepNote = ""
        model.setupState.begin(step)
        model.persistSetup()

        do {
            switch step {
            case .welcome:
                break
            case .prepareRuntime:
                try await prepareRuntime()
            case .connectGitHub:
                try await connectGitHub(token: token)
            case .provisionRunner:
                try await provisionRunner()
            case .verifyToolchain:
                try await verifyToolchain()
            case .testBuild:
                try await testBuild()
            case .finished:
                break
            }
            model.setupState.complete(step, note: stepNote)
            model.persistSetup()
        } catch {
            let message = (error as? GitHubError)?.message ?? error.localizedDescription
            errorText = message
            model.setupState.fail(step, note: message)
            model.persistSetup()
        }
        isWorking = false
    }

    // MARK: - Steps

    /// Workspace directories, project templates, and a self-check of the
    /// on-device Mach-O verifier with a binary assembled in memory.
    private func prepareRuntime() async throws {
        stepNote = "Creating the workspace…"
        let fm = FileManager.default
        let support = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        for name in ["Projects", "Artifacts", "Workspace"] {
            try fm.createDirectory(
                at: support.appendingPathComponent(name, isDirectory: true),
                withIntermediateDirectories: true)
        }

        stepNote = "Self-checking the Mach-O verifier…"
        var probe = Data()
        func append32(_ value: UInt32) {
            probe.append(contentsOf: [UInt8(value & 0xFF), UInt8((value >> 8) & 0xFF), UInt8((value >> 16) & 0xFF), UInt8((value >> 24) & 0xFF)])
        }
        append32(0xFEEDFACF)
        append32(0x0100_000C)  // arm64
        append32(0)
        append32(6)  // MH_DYLIB
        append32(0)  // ncmds
        append32(0)  // sizeofcmds
        append32(0)
        append32(0)
        let report = try MachOParser.verifyIOSDylib(probe)
        guard report.isArm64Dylib else {
            throw SetupFailure.verifierSelfCheckFailed
        }
        stepNote = "Runtime ready."
    }

    /// The token comes from the connect sheet; validate it live and keep it in
    /// the Keychain.
    private func connectGitHub(token: String?) async throws {
        let trimmed = (token ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty && model.account == nil {
            throw SetupFailure.tokenNeeded
        }
        if !trimmed.isEmpty {
            stepNote = "Signing in to GitHub…"
            let user = try await model.signIn(token: trimmed)
            stepNote = "Connected as \(user.login)."
        } else {
            stepNote = "Already connected as \(model.account?.login ?? "")."
        }
    }

    /// A private build repository plus the workflow file, written through the
    /// API so nobody edits YAML by hand.
    private func provisionRunner() async throws {
        let client = try model.makeClient()
        var owner = model.settings.buildRepositoryOwner
        var repo = model.settings.buildRepository
        var defaultBranch = "main"

        if repo.isEmpty {
            stepNote = "Creating the build repository…"
            let created = try await client.createRepository(
                .init(
                    name: "dylibstudio-builds",
                    description: "Dylib Studio remote builds (managed automatically)",
                    isPrivate: true,
                    autoInit: true))
            owner = created.fullName.split(separator: "/").first.map(String.init) ?? owner
            repo = created.name
            defaultBranch = created.defaultBranch
            model.settings.buildRepository = repo
            model.settings.buildRepositoryOwner = owner
            model.persistSettings()
        } else {
            let repos = try await client.listRepositories()
            if let match = repos.first(where: { $0.fullName == "\(owner)/\(repo)" }) {
                defaultBranch = match.defaultBranch
            }
        }

        stepNote = "Checking the build workflow…"
        let yaml = WorkflowTemplate.workflowYAML(
            .init(runner: model.settings.runner, xcode: model.settings.xcode))
        if let existing = try await client.readFile(
            owner: owner, repo: repo, path: WorkflowTemplate.workflowPath),
            let existingText = existing.decodedContent().flatMap({ String(data: $0, encoding: .utf8) }),
            existingText == yaml
        {
            stepNote = "Workflow is up to date."
            return
        }
        stepNote = "Writing the build workflow…"
        try await client.commitFiles(
            owner: owner, repo: repo,
            branch: defaultBranch,
            files: [WorkflowTemplate.workflowPath: yaml],
            message: "Dylib Studio: provision build workflow")
        stepNote = "Workflow ready in \(owner)/\(repo)."
    }

    /// A probe build: the smallest possible C dylib, compiled and linked for
    /// real, so the recorded Xcode, SDK and clang versions are facts.
    private func verifyToolchain() async throws {
        let client = try model.makeClient()
        let repository = try buildRepository()
        stepNote = "Running a toolchain probe build…"
        var probe = ProjectTemplates.makeProject(name: "Probe", language: .c)
        probe.settings.buildSystem = .direct
        let pipeline = BuildPipeline(client: client, repository: repository)
        let receipt = try await pipeline.build(project: probe) { _ in }
        model.setupState.xcodeVersion = receipt.report.xcodeVersion ?? ""
        model.setupState.sdkVersions = [receipt.report.sdkVersion]
        model.setupState.compilerVersion = receipt.report.compilerVersion
        stepNote =
            "\(receipt.report.xcodeVersion ?? "Xcode") · iOS SDK \(receipt.report.sdkVersion) · \(receipt.report.compilerVersion)"
    }

    /// The end-to-end test: a real template project, compiled, linked,
    /// retrieved, Mach-O-verified and saved as the first artifact.
    private func testBuild() async throws {
        let client = try model.makeClient()
        let repository = try buildRepository()
        stepNote = "Building a test dylib…"
        var project = ProjectTemplates.makeProject(name: "TestBuild", language: .c)
        project.settings.deploymentTarget = model.settings.defaultDeploymentTarget
        let pipeline = BuildPipeline(client: client, repository: repository)
        let receipt = try await pipeline.build(project: project) { _ in }
        let store = ArtifactStore()
        let artifact = store.save(receipt: receipt)
        model.reloadArtifacts()
        stepNote = "\(artifact.outputName) — \(artifact.sizeBytes.byteCountText) verified."
    }

    private func buildRepository() throws -> BuildPipeline.Repository {
        guard !model.settings.buildRepository.isEmpty else {
            throw SetupFailure.repositoryMissing
        }
        return BuildPipeline.Repository(
            owner: model.settings.buildRepositoryOwner,
            repo: model.settings.buildRepository,
            defaultBranch: "main")
    }

    enum SetupFailure: LocalizedError {
        case tokenNeeded
        case verifierSelfCheckFailed
        case repositoryMissing

        var errorDescription: String? {
            switch self {
            case .tokenNeeded: "A GitHub token is needed to continue."
            case .verifierSelfCheckFailed: "The Mach-O verifier failed its self-check."
            case .repositoryMissing: "The build repository has not been provisioned yet."
            }
        }
    }
}
