import Foundation
#if canImport(FoundationNetworking)
    import FoundationNetworking
#endif
import XCTest

@testable import DylibStudioCore

/// A scripted GitHub: remembers the dispatched build id, plays a run's
/// lifecycle with real stage markers in the job log, and finally serves a real
/// ZIP artifact containing a real Mach-O dylib. Nothing in the pipeline is
/// stubbed — only the network peer is simulated.
final class GitHubSimulator: @unchecked Sendable {
    let server = MockGitHubServer()
    private let lock = NSLock()
    private var buildId = ""
    private var runListCalls = 0
    private var runCalls = 0
    private var logCalls = 0

    init() {
        server.setHandler { [weak self] _, path, body in
            guard let self else { return (500, Data()) }
            return self.respond(path: path, body: body)
        }
    }

    private func respond(path: String, body: Data?) -> (Int, Data) {
        lock.lock()
        defer { lock.unlock() }
        switch path {
        case "/repos/octo/builds/git/ref/heads/main":
            return (200, Data(#"{"ref":"refs/heads/main","object":{"sha":"headsha","type":"commit"}}"#.utf8))
        case "/repos/octo/builds/git/commits/headsha":
            return (200, Data(#"{"sha":"headsha","tree":{"sha":"basetree"}}"#.utf8))
        case "/repos/octo/builds/git/trees":
            return (201, Data(#"{"sha":"newtree"}"#.utf8))
        case "/repos/octo/builds/git/commits":
            return (201, Data(#"{"sha":"newcommit"}"#.utf8))
        case "/repos/octo/builds/git/refs":
            return (201, Data(#"{"ref":"refs/heads/dylibstudio/x","object":{"sha":"newcommit","type":"commit"}}"#.utf8))
        case "/repos/octo/builds/actions/workflows/dylibstudio.yml/dispatches":
            if let body,
                let object = try? JSONSerialization.jsonObject(with: body) as? [String: Any],
                let inputs = object["inputs"] as? [String: String],
                let id = inputs["build_id"]
            {
                buildId = id
            }
            return (204, Data())
        case "/repos/octo/builds/actions/runs":
            runListCalls += 1
            if runListCalls == 1 {
                // The run has not appeared yet.
                return (200, Data(#"{"total_count":0,"workflow_runs":[]}"#.utf8))
            }
            let run = #"{"id":42,"status":"in_progress","head_branch":"dylibstudio/\#(buildId)","html_url":"https://github.com/octo/builds/actions/runs/42"}"#
            return (200, Data(#"{"total_count":1,"workflow_runs":[\#(run)]}"#.utf8))
        case "/repos/octo/builds/actions/runs/42":
            runCalls += 1
            if runCalls < 3 {
                return (200, Data(#"{"id":42,"status":"in_progress","head_branch":"x"}"#.utf8))
            }
            return (
                200,
                Data(#"{"id":42,"status":"completed","conclusion":"success","head_branch":"x","html_url":"https://github.com/octo/builds/actions/runs/42"}"#.utf8)
            )
        case "/repos/octo/builds/actions/runs/42/jobs":
            let steps =
                #"{"name":"Build the dylib","status":"in_progress","number":2},"# +
                #"{"name":"Upload the artifact","status":"queued","number":3}"#
            return (
                200,
                Data(#"{"jobs":[{"id":7,"name":"build","status":"in_progress","steps":[{"name":"Check out the build payload","status":"completed","number":1},\#(steps)]}]}"#.utf8)
            )
        case "/repos/octo/builds/actions/jobs/7/logs":
            logCalls += 1
            let header = "dylibstudio: SDK iphoneos 26.2 at /Applications/Xcode.app/.../iPhoneOS26.2.sdk\n"
            if logCalls == 1 {
                return (200, Data(header.utf8))
            }
            if logCalls == 2 {
                return (200, Data((header + "dylibstudio: stage=compile\nclang -c src/Test.c\n").utf8))
            }
            return (
                200,
                Data((header + "dylibstudio: stage=compile\ndylibstudio: stage=link\ndylibstudio: success=True size=368\n").utf8)
            )
        case "/repos/octo/builds/actions/runs/42/artifacts":
            let artifact =
                #"{"id":99,"name":"dylibstudio-\#(buildId)","size_in_bytes":963,"expired":false}"#
            return (200, Data(#"{"total_count":1,"artifacts":[\#(artifact)]}"#.utf8))
        case "/repos/octo/builds/actions/artifacts/99/zip":
            let zip = Data(base64Encoded: GeneratedFixtures.artifactZipBase64)!
            return (200, zip)
        default:
            if path.hasPrefix("/repos/octo/builds/git/ref/heads/") {
                // Any branch lookup (the payload branch right after creation).
                return (200, Data(#"{"ref":"refs/heads/x","object":{"sha":"headsha","type":"commit"}}"#.utf8))
            }
            if path.hasPrefix("/repos/octo/builds/git/refs/heads/dylibstudio/") {
                return (200, Data("{}".utf8))
            }
            return (404, Data(#"{"message":"Not Found"}"#.utf8))
        }
    }
}

/// Thread-safe recorder of progress events.
final class ProgressRecorder: @unchecked Sendable {
    private let lock = NSLock()
    private var events: [BuildProgress] = []

    func record(_ progress: BuildProgress) {
        lock.lock()
        defer { lock.unlock() }
        events.append(progress)
    }

    var stages: [BuildStage] {
        lock.lock()
        defer { lock.unlock() }
        return events.map { $0.stage }
    }
}

final class BuildPipelineEndToEndTests: XCTestCase {

    /// Project creation → payload → upload → remote compile/link → artifact
    /// retrieval → Mach-O verification, with only the GitHub peer simulated.
    func testTheWholePipeline() async throws {
        // 1. A real project from the C template.
        var project = ProjectTemplates.makeProject(name: "Test", language: .c)
        project.settings.frameworks = ["Foundation"]

        // 2. A pipeline against the scripted GitHub.
        let simulator = GitHubSimulator()
        let client = GitHubAPIClient(credentials: .init(token: "t"), transport: simulator.server)
        let pipeline = BuildPipeline(
            client: client,
            repository: .init(owner: "octo", repo: "builds", defaultBranch: "main"),
            pollInterval: .milliseconds(1),
            sleep: { _ in }
        )
        let recorder = ProgressRecorder()

        // 3. Build.
        let receipt = try await pipeline.build(project: project) { recorder.record($0) }

        // 4. The receipt is a genuine verified dylib with the runner's report.
        XCTAssertEqual(receipt.outputName, "libTest.dylib")
        XCTAssertEqual(receipt.report.sdkVersion, "26.2")
        XCTAssertTrue(receipt.report.success)
        let slice = try XCTUnwrap(receipt.machO.slices.first)
        XCTAssertEqual(slice.installName, "@rpath/libTest.dylib")
        XCTAssertTrue(slice.isDylib)
        let expectedDylib = try XCTUnwrap(Data(base64Encoded: GeneratedFixtures.fixtureDylibBase64))
        XCTAssertEqual(receipt.dylib, expectedDylib)

        // 5. The stages ran in order, including the remote compile and link.
        let stages = recorder.stages
        let order: [(BuildStage, BuildStage)] = [
            (.validating, .checkingSources),
            (.checkingSources, .resolvingDependencies),
            (.resolvingDependencies, .preparingConfiguration),
            (.preparingConfiguration, .uploading),
            (.uploading, .queued),
            (.queued, .compiling),
            (.compiling, .linking),
            (.linking, .inspecting),
            (.inspecting, .downloading),
            (.downloading, .verifying),
            (.verifying, .saving),
            (.saving, .finished),
        ]
        for (before, after) in order {
            guard let first = stages.firstIndex(of: before), let second = stages.firstIndex(of: after) else {
                return XCTFail("missing stages \(before) → \(after); saw \(stages)")
            }
            XCTAssertLessThan(first, second, "\(before) must precede \(after)")
        }
        XCTAssertEqual(stages.last, .finished)

        // 6. The payload that was committed contains the real build machinery.
        let treeRequest = try XCTUnwrap(
            simulator.server.requests.first { $0.path == "/repos/octo/builds/git/trees" })
        let treeBody = try XCTUnwrap(treeRequest.body)
        let treeObject = try XCTUnwrap(
            try JSONSerialization.jsonObject(with: treeBody) as? [String: Any])
        let entries = try XCTUnwrap(treeObject["tree"] as? [[String: Any]])
        let paths = Set(entries.compactMap { $0["path"] as? String })
        XCTAssertTrue(paths.contains("dylibstudio/build.sh"))
        XCTAssertTrue(paths.contains("dylibstudio/manifest.json"))
        XCTAssertTrue(paths.contains("src/Test.c"))
        XCTAssertTrue(paths.contains("src/Test.h"))
    }

    func testCancellationStopsBeforeDispatch() async throws {
        let simulator = GitHubSimulator()
        let client = GitHubAPIClient(credentials: .init(token: "t"), transport: simulator.server)
        let pipeline = BuildPipeline(
            client: client,
            repository: .init(owner: "octo", repo: "builds", defaultBranch: "main"),
            pollInterval: .milliseconds(1),
            sleep: { _ in }
        )
        await pipeline.cancel()
        let project = ProjectTemplates.makeProject(name: "Test", language: .c)
        do {
            _ = try await pipeline.build(project: project) { _ in }
            XCTFail("expected cancellation")
        } catch let error as BuildPipelineError {
            XCTAssertEqual(error, .cancelled)
        }
    }

    func testInvalidProjectFailsFast() async throws {
        let simulator = GitHubSimulator()
        let client = GitHubAPIClient(credentials: .init(token: "t"), transport: simulator.server)
        let pipeline = BuildPipeline(
            client: client,
            repository: .init(owner: "octo", repo: "builds", defaultBranch: "main"),
            pollInterval: .milliseconds(1),
            sleep: { _ in }
        )
        var project = ProjectTemplates.makeProject(name: "Test", language: .c)
        project.files.removeAll()
        do {
            _ = try await pipeline.build(project: project) { _ in }
            XCTFail("expected validation failure")
        } catch let error as BuildPipelineError {
            guard case .projectInvalid = error else {
                return XCTFail("expected projectInvalid, got \(error)")
            }
        }
        XCTAssertTrue(simulator.server.requests.isEmpty, "nothing should reach GitHub")
    }

    func testShellUnsafeFlagsAreRefused() async throws {
        let simulator = GitHubSimulator()
        let client = GitHubAPIClient(credentials: .init(token: "t"), transport: simulator.server)
        let pipeline = BuildPipeline(
            client: client,
            repository: .init(owner: "octo", repo: "builds", defaultBranch: "main"),
            pollInterval: .milliseconds(1),
            sleep: { _ in }
        )
        var project = ProjectTemplates.makeProject(name: "Test", language: .c)
        project.settings.cFlags = ["$(rm -rf /)"]
        do {
            _ = try await pipeline.build(project: project) { _ in }
            XCTFail("expected rejection")
        } catch let error as BuildPipelineError {
            guard case .projectInvalid = error else {
                return XCTFail("expected projectInvalid, got \(error)")
            }
        }
    }
}
