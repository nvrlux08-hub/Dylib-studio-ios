import Foundation
#if canImport(FoundationNetworking)
    import FoundationNetworking
#endif
import XCTest

@testable import DylibStudioCore

/// A programmable stand-in for api.github.com: every request is recorded, and
/// a handler decides the response.
final class MockGitHubServer: GitHubTransport, @unchecked Sendable {
    struct Recorded {
        var method: String
        var path: String
        var body: Data?
        var headers: [String: String]
    }

    private let lock = NSLock()
    private var recorded: [Recorded] = []
    private var handler: @Sendable (Int, String, Data?) -> (Int, Data)

    init(handler: @escaping @Sendable (Int, String, Data?) -> (Int, Data) = { _, _, _ in
        (404, Data(#"{"message":"Not Found"}"#.utf8))
    }) {
        self.handler = handler
    }

    // Locking lives in synchronous helpers; async code calls these instead of
    // touching NSLock directly.

    private func note(_ entry: Recorded) -> Int {
        lock.lock()
        defer { lock.unlock() }
        recorded.append(entry)
        return recorded.count - 1
    }

    private func currentHandler() -> @Sendable (Int, String, Data?) -> (Int, Data) {
        lock.lock()
        defer { lock.unlock() }
        return handler
    }

    var requests: [Recorded] {
        lock.lock()
        defer { lock.unlock() }
        return recorded
    }

    func setHandler(_ handler: @escaping @Sendable (Int, String, Data?) -> (Int, Data)) {
        lock.lock()
        defer { lock.unlock() }
        self.handler = handler
    }

    func send(_ request: URLRequest) async throws -> (Data, Int) {
        let index = note(
            Recorded(
                method: request.httpMethod ?? "GET",
                path: request.url?.path ?? "",
                body: request.httpBody,
                headers: request.allHTTPHeaderFields ?? [:]
            ))
        let (status, data) = currentHandler()(index, request.url?.path ?? "", request.httpBody)
        return (data, status)
    }
}

final class GitHubClientTests: XCTestCase {

    func testRequestsCarryTheTokenAndVersion() async throws {
        let server = MockGitHubServer { _, _, _ in
            (200, Data(#"{"login":"octo","id":1,"avatar_url":"https://a/b"}"#.utf8))
        }
        let client = GitHubAPIClient(
            credentials: .init(token: "secret-token"), transport: server)
        let user = try await client.fetchUser()
        XCTAssertEqual(user.login, "octo")
        let request = try XCTUnwrap(server.requests.first)
        XCTAssertEqual(request.headers["Authorization"], "Bearer secret-token")
        let version = request.headers.first { $0.key.lowercased() == "x-github-api-version" }
        XCTAssertEqual(version?.value, "2022-11-28")
        XCTAssertEqual(request.path, "/user")
    }

    func testErrorMapping() async throws {
        for (status, payload, expectUnauthorized) in [
            (401, #"{"message":"Bad credentials"}"#, true),
            (403, #"{"message":"API rate limit exceeded"}"#, false),
            (404, #"{"message":"Not Found"}"#, false),
            (500, #"{"message":"boom"}"#, false),
        ] {
            let server = MockGitHubServer { _, _, _ in (status, Data(payload.utf8)) }
            let client = GitHubAPIClient(credentials: .init(token: "t"), transport: server)
            do {
                _ = try await client.fetchUser()
                XCTFail("expected an error for \(status)")
            } catch let error as GitHubError {
                if expectUnauthorized {
                    XCTAssertEqual(error, .unauthorized)
                } else if status == 403 {
                    guard case .rateLimited = error else {
                        return XCTFail("expected rateLimited, got \(error)")
                    }
                } else if status == 404 {
                    XCTAssertEqual(error, .notFound)
                } else {
                    guard case .server(let code, _) = error else {
                        return XCTFail("expected server error, got \(error)")
                    }
                    XCTAssertEqual(code, status)
                }
            }
        }
    }

    func testDispatchBodyShape() async throws {
        let server = MockGitHubServer { _, _, _ in (204, Data()) }
        let client = GitHubAPIClient(credentials: .init(token: "t"), transport: server)
        try await client.dispatchBuild(
            owner: "octo", repo: "builds", workflowFile: "dylibstudio.yml",
            ref: "dylibstudio/abc", buildId: "abc")
        let request = try XCTUnwrap(server.requests.first)
        XCTAssertEqual(request.method, "POST")
        XCTAssertEqual(request.path, "/repos/octo/builds/actions/workflows/dylibstudio.yml/dispatches")
        let body = try XCTUnwrap(request.body)
        let object = try XCTUnwrap(
            try JSONSerialization.jsonObject(with: body) as? [String: Any])
        XCTAssertEqual(object["ref"] as? String, "dylibstudio/abc")
        let inputs = try XCTUnwrap(object["inputs"] as? [String: String])
        XCTAssertEqual(inputs["build_id"], "abc")
    }

    func testReadFileReturnsNilOn404() async throws {
        let server = MockGitHubServer { _, _, _ in (404, Data(#"{"message":"Not Found"}"#.utf8)) }
        let client = GitHubAPIClient(credentials: .init(token: "t"), transport: server)
        let file = try await client.readFile(owner: "o", repo: "r", path: ".github/workflows/dylibstudio.yml")
        XCTAssertNil(file)
    }

    func testCommitFilesWalksTheGitDataAPI() async throws {
        let server = MockGitHubServer { _, path, _ in
            switch path {
            case "/repos/o/r/git/ref/heads/dylibstudio/x":
                return (200, Data(#"{"ref":"refs/heads/dylibstudio/x","object":{"sha":"aaa","type":"commit"}}"#.utf8))
            case "/repos/o/r/git/commits/aaa":
                return (200, Data(#"{"sha":"aaa","tree":{"sha":"ttt"}}"#.utf8))
            case "/repos/o/r/git/trees":
                return (201, Data(#"{"sha":"ttt2"}"#.utf8))
            case "/repos/o/r/git/commits":
                return (201, Data(#"{"sha":"ccc"}"#.utf8))
            case "/repos/o/r/git/refs/heads/dylibstudio/x":
                return (200, Data("{}".utf8))
            default:
                return (404, Data(#"{"message":"Not Found"}"#.utf8))
            }
        }
        let client = GitHubAPIClient(credentials: .init(token: "t"), transport: server)
        try await client.commitFiles(
            owner: "o", repo: "r", branch: "dylibstudio/x",
            files: ["dylibstudio/build.sh": "#!/bin/bash\n"], message: "build x")
        let paths = server.requests.map { $0.path }
        XCTAssertTrue(paths.contains("/repos/o/r/git/trees"))
        XCTAssertTrue(paths.contains("/repos/o/r/git/commits"))
        XCTAssertTrue(paths.contains("/repos/o/r/git/refs/heads/dylibstudio/x"))
    }
}
