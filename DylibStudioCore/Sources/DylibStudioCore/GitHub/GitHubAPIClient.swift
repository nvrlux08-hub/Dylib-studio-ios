import Foundation
#if canImport(FoundationNetworking)
    import FoundationNetworking
#endif

/// How requests leave the device. The production implementation is a plain
/// `URLSession`; tests swap in a stub.
public protocol GitHubTransport: Sendable {
    func send(_ request: URLRequest) async throws -> (Data, Int)
}

public struct URLSessionTransport: GitHubTransport {
    public init() {}

    public func send(_ request: URLRequest) async throws -> (Data, Int) {
        #if canImport(FoundationNetworking)
            // Linux Foundation lacks the async URLSession surface.
            return try await withCheckedThrowingContinuation { continuation in
                let task = URLSession.shared.dataTask(with: request) { data, response, error in
                    if let error {
                        continuation.resume(throwing: GitHubError.transport(error.localizedDescription))
                        return
                    }
                    let status = (response as? HTTPURLResponse)?.statusCode ?? 0
                    continuation.resume(returning: (data ?? Data(), status))
                }
                task.resume()
            }
        #else
            let (data, response) = try await URLSession.shared.data(for: request)
            let status = (response as? HTTPURLResponse)?.statusCode ?? 0
            return (data, status)
        #endif
    }
}

/// A REST client for exactly the calls the build pipeline needs: account,
/// repositories, the workflow file, payload commits, dispatch, run and job
/// status, logs, artifact download, cancellation and cleanup. The token goes
/// in the Authorization header and nowhere else — never in a URL or a log.
public struct GitHubAPIClient: Sendable {
    public struct Credentials: Sendable {
        public var token: String
        public init(token: String) {
            self.token = token
        }
    }

    public var apiBase: URL
    public var credentials: Credentials
    public var transport: any GitHubTransport

    public init(
        apiBase: URL = URL(string: "https://api.github.com")!,
        credentials: Credentials,
        transport: any GitHubTransport = URLSessionTransport()
    ) {
        self.apiBase = apiBase
        self.credentials = credentials
        self.transport = transport
    }

    // MARK: - Request plumbing

    private func request(
        _ path: String,
        method: String = "GET",
        query: [URLQueryItem] = [],
        body: Data? = nil
    ) throws -> URLRequest {
        guard var components = URLComponents(url: apiBase, resolvingAgainstBaseURL: false) else {
            throw GitHubError.transport("bad API base")
        }
        components.path = apiBase.path + path
        components.queryItems = query.isEmpty ? nil : query
        guard let url = components.url else {
            throw GitHubError.transport("bad request path")
        }
        var request = URLRequest(url: url)
        request.httpMethod = method
        request.setValue("Bearer \(credentials.token)", forHTTPHeaderField: "Authorization")
        request.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
        request.setValue("2022-11-28", forHTTPHeaderField: "X-GitHub-Api-Version")
        request.setValue("dylib-studio", forHTTPHeaderField: "User-Agent")
        if let body {
            request.httpBody = body
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        }
        return request
    }

    private func decode<T: Decodable>(_ type: T.Type, from data: Data) throws -> T {
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        do {
            return try decoder.decode(T.self, from: data)
        } catch {
            throw GitHubError.decoding(String(describing: error))
        }
    }

    private func encode<T: Encodable>(_ value: T) throws -> Data {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        return try encoder.encode(value)
    }

    private func perform<T: Decodable>(
        _ type: T.Type,
        path: String,
        method: String = "GET",
        query: [URLQueryItem] = [],
        body: Data? = nil
    ) async throws -> T {
        let (data, status) = try await raw(path: path, method: method, query: query, body: body)
        try check(status, data: data)
        return try decode(T.self, from: data)
    }

    private func raw(
        path: String,
        method: String = "GET",
        query: [URLQueryItem] = [],
        body: Data? = nil
    ) async throws -> (Data, Int) {
        let request = try request(path, method: method, query: query, body: body)
        do {
            return try await transport.send(request)
        } catch let error as GitHubError {
            throw error
        } catch {
            throw GitHubError.transport(error.localizedDescription)
        }
    }

    private func check(_ status: Int, data: Data) throws {
        switch status {
        case 200..<300:
            return
        case 401:
            throw GitHubError.unauthorized
        case 403, 429:
            let message = Self.message(from: data)
            if status == 429 || message.lowercased().contains("rate limit") {
                throw GitHubError.rateLimited(resetEpoch: nil)
            }
            throw GitHubError.forbidden(message)
        case 404:
            throw GitHubError.notFound
        default:
            throw GitHubError.server(status: status, message: Self.message(from: data))
        }
    }

    static func message(from data: Data) -> String {
        if let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
            let message = object["message"] as? String
        {
            return message
        }
        return String(data: data.prefix(200), encoding: .utf8) ?? "no details"
    }

    // MARK: - Account and repositories

    public func fetchUser() async throws -> GitHubModels.User {
        try await perform(GitHubModels.User.self, path: "/user")
    }

    public func listRepositories() async throws -> [GitHubModels.Repository] {
        try await perform(
            [GitHubModels.Repository].self, path: "/user/repos",
            query: [
                URLQueryItem(name: "per_page", value: "100"),
                URLQueryItem(name: "sort", value: "updated"),
            ])
    }

    public func createRepository(_ request: GitHubModels.CreateRepositoryRequest) async throws
        -> GitHubModels.Repository
    {
        try await perform(
            GitHubModels.Repository.self, path: "/user/repos", method: "POST",
            body: try encode(request))
    }

    // MARK: - Workflow file provisioning

    /// Reads a file, or returns nil on 404.
    public func readFile(owner: String, repo: String, path: String, ref: String? = nil) async throws
        -> GitHubModels.ContentFile?
    {
        var query: [URLQueryItem] = []
        if let ref { query.append(URLQueryItem(name: "ref", value: ref)) }
        do {
            return try await perform(
                GitHubModels.ContentFile.self, path: "/repos/\(owner)/\(repo)/contents/\(path)",
                query: query)
        } catch GitHubError.notFound {
            return nil
        }
    }

    /// Commits plain-text files onto `branch` in one commit (Git Data API), so
    /// a whole build payload lands atomically.
    public func commitFiles(
        owner: String,
        repo: String,
        branch: String,
        files: [String: String],
        message: String
    ) async throws {
        let head = try await refSHA(owner: owner, repo: repo, ref: "heads/\(branch)")
        let tree = try await perform(
            GitHubModels.Tree.self, path: "/repos/\(owner)/\(repo)/git/trees", method: "POST",
            body: try encode(
                GitHubModels.CreateTreeRequest(
                    baseTree: try await commitTreeSHA(owner: owner, repo: repo, commitSHA: head),
                    tree: files.map { GitHubModels.TreeEntry(path: $0.key, content: $0.value) }
                )))
        let commit = try await perform(
            GitHubModels.Commit.self, path: "/repos/\(owner)/\(repo)/git/commits", method: "POST",
            body: try encode(
                GitHubModels.CommitRequest(
                    message: message,
                    tree: tree.sha,
                    parents: [head],
                    committer: .init(name: "Dylib Studio", email: "dylibstudio@localhost")
                )))
        _ = try await raw(
            path: "/repos/\(owner)/\(repo)/git/refs/heads/\(branch)", method: "PATCH",
            body: try encode(GitHubModels.RefRequest(ref: "refs/heads/\(branch)", sha: commit.sha)))
    }

    /// Creates `branch` at `sha` (the API wants refs/heads/… and full SHAs).
    public func createBranch(owner: String, repo: String, branch: String, at sha: String) async throws {
        let (data, status) = try await raw(
            path: "/repos/\(owner)/\(repo)/git/refs", method: "POST",
            body: try encode(GitHubModels.RefRequest(ref: "refs/heads/\(branch)", sha: sha)))
        if status != 201 {
            try check(status, data: data)
        }
    }

    public func refSHA(owner: String, repo: String, ref: String) async throws -> String {
        let reference = try await perform(
            GitHubModels.Ref.self, path: "/repos/\(owner)/\(repo)/git/ref/\(ref)")
        return reference.object.sha
    }

    func commitTreeSHA(owner: String, repo: String, commitSHA: String) async throws -> String {
        struct Wrapper: Decodable {
            struct Inner: Decodable { let sha: String }
            let tree: Inner
        }
        let wrapper = try await perform(
            Wrapper.self, path: "/repos/\(owner)/\(repo)/git/commits/\(commitSHA)")
        return wrapper.tree.sha
    }

    public func deleteBranch(owner: String, repo: String, branch: String) async throws {
        let (data, status) = try await raw(
            path: "/repos/\(owner)/\(repo)/git/refs/heads/\(branch)", method: "DELETE")
        if status != 204 && status != 404 {
            try check(status, data: data)
        }
    }

    // MARK: - Runs

    public func dispatchBuild(
        owner: String,
        repo: String,
        workflowFile: String,
        ref: String,
        buildId: String
    ) async throws {
        struct Body: Encodable {
            let ref: String
            let inputs: [String: String]
        }
        let (data, status) = try await raw(
            path: "/repos/\(owner)/\(repo)/actions/workflows/\(workflowFile)/dispatches",
            method: "POST",
            body: try encode(Body(ref: ref, inputs: ["build_id": buildId])))
        if status != 204 {
            try check(status, data: data)
        }
    }

    public func runs(owner: String, repo: String, branch: String? = nil) async throws -> [GitHubModels.WorkflowRun] {
        var query = [URLQueryItem(name: "per_page", value: "50")]
        if let branch {
            query.append(URLQueryItem(name: "head_branch", value: branch))
        }
        let page = try await perform(
            GitHubModels.WorkflowRunsPage.self, path: "/repos/\(owner)/\(repo)/actions/runs",
            query: query)
        return page.workflowRuns
    }

    public func run(owner: String, repo: String, runId: Int) async throws -> GitHubModels.WorkflowRun {
        try await perform(
            GitHubModels.WorkflowRun.self, path: "/repos/\(owner)/\(repo)/actions/runs/\(runId)")
    }

    public func jobs(owner: String, repo: String, runId: Int) async throws -> [GitHubModels.WorkflowJob] {
        let page = try await perform(
            GitHubModels.JobsPage.self, path: "/repos/\(owner)/\(repo)/actions/runs/\(runId)/jobs")
        return page.jobs
    }

    /// The full log of one job as plain text.
    public func jobLog(owner: String, repo: String, jobId: Int) async throws -> String {
        let (data, status) = try await raw(path: "/repos/\(owner)/\(repo)/actions/jobs/\(jobId)/logs")
        guard (200..<300).contains(status) else {
            try check(status, data: data)
            return ""
        }
        return String(data: data, encoding: .utf8) ?? ""
    }

    public func artifacts(owner: String, repo: String, runId: Int) async throws -> [GitHubModels.Artifact] {
        let page = try await perform(
            GitHubModels.ArtifactsPage.self, path: "/repos/\(owner)/\(repo)/actions/runs/\(runId)/artifacts")
        return page.artifacts
    }

    /// The ZIP of one artifact, ready for `ZipArchive`.
    public func artifactZip(owner: String, repo: String, artifactId: Int) async throws -> Data {
        let (data, status) = try await raw(
            path: "/repos/\(owner)/\(repo)/actions/artifacts/\(artifactId)/zip")
        guard (200..<300).contains(status) else {
            try check(status, data: data)
            return Data()
        }
        return data
    }

    public func cancelRun(owner: String, repo: String, runId: Int) async throws {
        let (data, status) = try await raw(
            path: "/repos/\(owner)/\(repo)/actions/runs/\(runId)/cancel", method: "POST")
        if status != 202 {
            try check(status, data: data)
        }
    }
}
