import Foundation

/// The stages the Build Dylib button walks through, in order. Everything up to
/// `.uploading` happens on the device; `.compiling` and `.linking` are reported
/// by the macOS runner itself (stage markers in the job log), and the last
/// stages run on the device again.
public enum BuildStage: String, Codable, Sendable, CaseIterable, Identifiable {
    case validating
    case checkingSources
    case resolvingDependencies
    case preparingConfiguration
    case uploading
    case queued
    case compiling
    case linking
    case inspecting
    case downloading
    case verifying
    case saving
    case finished

    public var id: String { rawValue }

    public var title: String {
        switch self {
        case .validating: "Validate project"
        case .checkingSources: "Check source files"
        case .resolvingDependencies: "Resolve dependencies"
        case .preparingConfiguration: "Prepare build configuration"
        case .uploading: "Upload to macOS runner"
        case .queued: "Waiting in the build queue"
        case .compiling: "Compile with Apple Clang"
        case .linking: "Link dynamic library"
        case .inspecting: "Inspect architecture and dependencies"
        case .downloading: "Download artifact"
        case .verifying: "Verify Mach-O"
        case .saving: "Save artifact"
        case .finished: "Finished"
        }
    }
}

public struct BuildProgress: Sendable, Equatable {
    public var stage: BuildStage
    /// One line about what is happening right now.
    public var detail: String
    /// Remote job steps, when the run has started.
    public var remoteSteps: [GitHubModels.WorkflowStep]

    public init(stage: BuildStage, detail: String = "", remoteSteps: [GitHubModels.WorkflowStep] = []) {
        self.stage = stage
        self.detail = detail
        self.remoteSteps = remoteSteps
    }
}

/// The receipt of one successful build: what was produced, how, and where the
/// pieces live.
public struct ArtifactReceipt: Sendable, Equatable {
    public var buildId: String
    public var runId: Int
    public var runURL: String?
    public var projectName: String
    public var outputName: String
    public var dylib: Data
    public var report: BuildReport
    public var machO: MachOReport
    public var remoteLog: String
    public var totalDuration: TimeInterval
    /// The settings the build ran with (config, deployment target, SDK, arch).
    public var settings: BuildSettings

    public init(
        buildId: String,
        runId: Int,
        runURL: String?,
        projectName: String,
        outputName: String,
        dylib: Data,
        report: BuildReport,
        machO: MachOReport,
        remoteLog: String,
        totalDuration: TimeInterval,
        settings: BuildSettings
    ) {
        self.buildId = buildId
        self.runId = runId
        self.runURL = runURL
        self.projectName = projectName
        self.outputName = outputName
        self.dylib = dylib
        self.report = report
        self.machO = machO
        self.remoteLog = remoteLog
        self.totalDuration = totalDuration
        self.settings = settings
    }
}

public enum BuildPipelineError: Error, Equatable, Sendable {
    case projectInvalid([String])
    case payloadFailed(String)
    case remoteBuildFailed(conclusion: String, log: String)
    case artifactMissing(String)
    case verificationFailed(String)
    case cancelled
    case timedOut
}

/// Drives one build from validation to a verified artifact. It owns the
/// GitHub conversation; the app turns `BuildProgress` into UI and stores the
/// returned receipt. Polling is driven by `runs`/`jobs`/`jobLog`; the compile
/// and link stages advance when the runner's log carries the markers that
/// `build.sh` prints.
public actor BuildPipeline {
    public struct Repository: Sendable, Equatable {
        public var owner: String
        public var name: String
        public var defaultBranch: String
        public init(owner: String, repo: String, defaultBranch: String = "main") {
            self.owner = owner
            self.name = repo
            self.defaultBranch = defaultBranch
        }
    }

    let client: GitHubAPIClient
    let repository: Repository
    let workflowParameters: WorkflowTemplate.Parameters
    let pollInterval: Duration
    let timeoutSeconds: Double
    let sleep: @Sendable (Duration) async throws -> Void

    private var cancelled = false
    private var activeRunId: Int?

    public init(
        client: GitHubAPIClient,
        repository: Repository,
        workflowParameters: WorkflowTemplate.Parameters = .init(),
        pollInterval: Duration = .seconds(5),
        timeoutSeconds: Double = 30 * 60,
        sleep: @Sendable @escaping (Duration) async throws -> Void = { try await Task.sleep(for: $0) }
    ) {
        self.client = client
        self.repository = repository
        self.workflowParameters = workflowParameters
        self.pollInterval = pollInterval
        self.timeoutSeconds = timeoutSeconds
        self.sleep = sleep
    }

    public func cancel() {
        cancelled = true
        if let runId = activeRunId {
            Task {
                try? await client.cancelRun(owner: repository.owner, repo: repository.name, runId: runId)
            }
        }
    }

    private func checkCancelled() throws {
        if cancelled { throw BuildPipelineError.cancelled }
    }

    // MARK: - The run

    public func build(
        project: Project,
        onProgress: @Sendable @escaping (BuildProgress) -> Void
    ) async throws -> ArtifactReceipt {
        let startedAt = Date()
        let buildId = Self.makeBuildId()
        let branch = WorkflowTemplate.buildBranch(buildId)

        // 1. Validate the project.
        onProgress(BuildProgress(stage: .validating, detail: project.name))
        let problems = project.validationProblems()
        guard problems.isEmpty else { throw BuildPipelineError.projectInvalid(problems) }
        try checkCancelled()

        // 2. Check the source files.
        onProgress(BuildProgress(stage: .checkingSources, detail: "\(project.files.count) files"))
        for file in project.files {
            if file.contents.isEmpty && file.role == .source {
                throw BuildPipelineError.projectInvalid(["\(file.name) is empty."])
            }
            guard file.contents.data(using: .utf8) != nil else {
                throw BuildPipelineError.projectInvalid(["\(file.name) is not UTF-8 text."])
            }
        }
        try checkCancelled()

        // 3. Resolve dependencies. Flags and framework names are placed in the
        // runner script verbatim, so only characters that cannot mean anything
        // to a shell are allowed through.
        onProgress(BuildProgress(stage: .resolvingDependencies, detail: project.settings.frameworks.joined(separator: ", ")))
        let shellSafe = CharacterSet(
            charactersIn: "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./+=:,@ ")
        for flag in project.settings.cFlags + project.settings.ldFlags {
            if flag.unicodeScalars.contains(where: { !shellSafe.contains($0) }) {
                throw BuildPipelineError.projectInvalid(["A flag contains unsupported characters: \(flag)"])
            }
        }
        for framework in project.settings.frameworks {
            if framework.isEmpty || framework.contains("/") || framework.contains(" ") {
                throw BuildPipelineError.projectInvalid(["Not a framework name: \(framework)"])
            }
            if framework.unicodeScalars.contains(where: { !shellSafe.contains($0) }) {
                throw BuildPipelineError.projectInvalid(["Not a framework name: \(framework)"])
            }
        }
        try checkCancelled()

        // 4. Prepare the build configuration.
        onProgress(BuildProgress(stage: .preparingConfiguration, detail: project.settings.configuration.displayName))
        let manifest = BuildManifest(
            buildId: buildId,
            projectName: project.name,
            bundleIdentifier: project.bundleIdentifier,
            language: project.language,
            sources: project.sourceFiles.map { "src/\($0.name)" },
            headers: project.headerFiles.map { "src/\($0.name)" },
            settings: project.settings
        )
        let payload: [String: String]
        do {
            var files = try BuildScript.payloadFiles(manifest: manifest)
            for file in project.files {
                files["src/\(file.name)"] = file.contents
            }
            payload = files
        } catch {
            throw BuildPipelineError.payloadFailed(String(describing: error))
        }
        try checkCancelled()

        // 5. Upload the payload and dispatch the run.
        onProgress(BuildProgress(stage: .uploading, detail: "Committing \(payload.count) files"))
        let head = try await client.refSHA(
            owner: repository.owner, repo: repository.name, ref: "heads/\(repository.headBranch)")
        try await client.createBranch(
            owner: repository.owner, repo: repository.name, branch: branch, at: head)
        try await client.commitFiles(
            owner: repository.owner, repo: repository.name, branch: branch,
            files: payload,
            message: "Dylib Studio build \(buildId) — \(project.name)")
        try await client.dispatchBuild(
            owner: repository.owner, repo: repository.name,
            workflowFile: "dylibstudio.yml",
            ref: branch,
            buildId: buildId)
        try checkCancelled()

        // 6–7. Wait for the run; compile and link happen on the macOS runner.
        onProgress(BuildProgress(stage: .queued, detail: "Dispatched \(buildId)"))
        let (run, log) = try await waitForRun(branch: branch, buildId: buildId, onProgress: onProgress)
        activeRunId = run.id
        guard run.succeeded else {
            throw BuildPipelineError.remoteBuildFailed(conclusion: run.conclusion ?? "unknown", log: log)
        }
        try checkCancelled()

        // 8. Inspect what came back (remote metadata first).
        onProgress(BuildProgress(stage: .inspecting, detail: "Reading build metadata"))
        // 9. Download the artifact.
        onProgress(BuildProgress(stage: .downloading, detail: "Fetching \(WorkflowTemplate.artifactName(buildId))"))
        let artifactFiles = try await downloadArtifact(buildId: buildId, runId: run.id)
        guard let dylibEntry = artifactFiles.first(where: { $0.key.hasSuffix(".dylib") }) else {
            throw BuildPipelineError.artifactMissing("no .dylib in the artifact")
        }
        var report: BuildReport?
        if let metadataData = artifactFiles["metadata.json"] {
            report = try? JSONDecoder().decode(BuildReport.self, from: metadataData)
        }
        let remoteLog = artifactFiles["build.log"].flatMap { String(data: $0, encoding: .utf8) } ?? log

        // 10. Verify it is a genuine Mach-O dynamic library, then keep it.
        onProgress(BuildProgress(stage: .verifying, detail: dylibEntry.key))
        let machO: MachOReport
        do {
            machO = try MachOParser.verifyIOSDylib(dylibEntry.value)
        } catch {
            throw BuildPipelineError.verificationFailed(String(describing: error))
        }

        onProgress(BuildProgress(stage: .saving, detail: dylibEntry.key))
        let receipt = ArtifactReceipt(
            buildId: buildId,
            runId: run.id,
            runURL: run.htmlUrl,
            projectName: project.name,
            outputName: report?.outputName ?? URL(fileURLWithPath: dylibEntry.key).lastPathComponent,
            dylib: dylibEntry.value,
            report: report
                ?? BuildReport(
                    buildId: buildId, success: true, compilerVersion: "", sdkPath: "",
                    sdkVersion: "", outputName: dylibEntry.key,
                    sizeBytes: dylibEntry.value.count, fileDescription: "",
                    linkedLibraries: machO.slices.first?.dependencies ?? [],
                    machOHeaders: [], signingInfo: "unknown", diagnostics: [], durationSeconds: 0),
            machO: machO,
            remoteLog: remoteLog,
            totalDuration: Date().timeIntervalSince(startedAt),
            settings: project.settings
        )
        onProgress(BuildProgress(stage: .finished, detail: receipt.outputName))
        return receipt
    }

    // MARK: - Polling

    func waitForRun(
        branch: String,
        buildId: String,
        onProgress: @Sendable @escaping (BuildProgress) -> Void
    ) async throws -> (GitHubModels.WorkflowRun, String) {
        let deadline = Date().addingTimeInterval(timeoutSeconds)
        var lastLog = ""
        var sawCompile = false
        var sawLink = false

        // The dispatch is accepted before the run appears; poll until it does.
        var run: GitHubModels.WorkflowRun?
        while run == nil {
            try checkCancelled()
            if Date() > deadline { throw BuildPipelineError.timedOut }
            let runs = try await client.runs(owner: repository.owner, repo: repository.name, branch: branch)
            run = runs.first
            if run == nil {
                try await sleep(pollInterval)
            }
        }
        var current = run!

        while true {
            try checkCancelled()
            if Date() > deadline { throw BuildPipelineError.timedOut }

            current = try await client.run(owner: repository.owner, repo: repository.name, runId: current.id)
            let jobs = try await client.jobs(owner: repository.owner, repo: repository.name, runId: current.id)
            let steps = jobs.flatMap { $0.steps ?? [] }

            // Real compile/link progress from the runner's own log.
            if let job = jobs.first {
                let log = (try? await client.jobLog(owner: repository.owner, repo: repository.name, jobId: job.id)) ?? ""
                if !log.isEmpty { lastLog = log }
                if !sawCompile && log.contains("dylibstudio: stage=compile") {
                    sawCompile = true
                    onProgress(BuildProgress(stage: .compiling, detail: "Apple Clang + iOS SDK", remoteSteps: steps))
                }
                if sawCompile && !sawLink && log.contains("dylibstudio: stage=link") {
                    sawLink = true
                    onProgress(BuildProgress(stage: .linking, detail: "Producing \(WorkflowTemplate.artifactName(buildId))", remoteSteps: steps))
                }
            }

            if current.isFinished {
                return (current, lastLog)
            }
            let stage: BuildStage = sawLink ? .linking : (sawCompile ? .compiling : .queued)
            onProgress(BuildProgress(stage: stage, detail: current.status ?? "", remoteSteps: steps))
            try await sleep(pollInterval)
        }
    }

    // MARK: - Artifact retrieval

    func downloadArtifact(buildId: String, runId: Int) async throws -> [String: Data] {
        let artifacts = try await client.artifacts(owner: repository.owner, repo: repository.name, runId: runId)
        let name = WorkflowTemplate.artifactName(buildId)
        guard let artifact = artifacts.first(where: { $0.name == name && !$0.expired }) else {
            throw BuildPipelineError.artifactMissing("artifact \(name) not found (expired: \(artifacts.contains { $0.name == name }))")
        }
        let zip = try await client.artifactZip(
            owner: repository.owner, repo: repository.name, artifactId: artifact.id)
        let archive = try ZipArchive(data: zip)
        return try archive.readAllFiles()
    }

    static func makeBuildId() -> String {
        // 12 hex characters: short enough for a branch name, unique enough for
        // concurrent builds.
        var generator = SystemRandomNumberGenerator()
        return (0..<6)
            .map { _ in UInt8.random(in: 0...255, using: &generator) }
            .map { String(format: "%02x", $0) }
            .joined()
    }
}

extension BuildPipeline.Repository {
    /// The branch the workflow file is provisioned on and payloads fork from.
    public var headBranch: String { defaultBranch }
}
