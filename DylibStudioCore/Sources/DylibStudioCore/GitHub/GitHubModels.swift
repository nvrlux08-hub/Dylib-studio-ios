import Foundation

/// The slices of the GitHub REST API Dylib Studio talks to. Only the fields
/// the app reads are declared; every type decodes from the API's JSON.
public enum GitHubModels {

    public struct User: Codable, Equatable, Sendable {
        public var login: String
        public var id: Int
        public var avatarUrl: String?

        enum CodingKeys: String, CodingKey {
            case login, id
            case avatarUrl = "avatar_url"
        }
    }

    public struct Repository: Codable, Equatable, Sendable, Identifiable {
        public var id: Int
        public var name: String
        public var fullName: String
        public var isPrivate: Bool
        public var defaultBranch: String
        public var htmlUrl: String

        enum CodingKeys: String, CodingKey {
            case id, name
            case fullName = "full_name"
            case isPrivate = "private"
            case defaultBranch = "default_branch"
            case htmlUrl = "html_url"
        }
    }

    public struct CreateRepositoryRequest: Codable, Equatable, Sendable {
        public var name: String
        public var description: String
        public var isPrivate: Bool
        public var autoInit: Bool

        enum CodingKeys: String, CodingKey {
            case name, description
            case isPrivate = "private"
            case autoInit = "auto_init"
        }

        public init(name: String, description: String, isPrivate: Bool = true, autoInit: Bool = true) {
            self.name = name
            self.description = description
            self.isPrivate = isPrivate
            self.autoInit = autoInit
        }
    }

    /// One file as the contents API returns it (base64 content) or as the app
    /// writes it through the Git Data API (plain content in a tree entry).
    public struct ContentFile: Codable, Equatable, Sendable {
        public var name: String
        public var path: String
        public var sha: String
        public var size: Int
        public var content: String?
        public var encoding: String?

        public func decodedContent() -> Data? {
            guard let content else { return nil }
            return Data(base64Encoded: content.replacingOccurrences(of: "\n", with: ""))
        }
    }

    public struct Ref: Codable, Equatable, Sendable {
        public struct Object: Codable, Equatable, Sendable {
            public var sha: String
            public var type: String

            enum CodingKeys: String, CodingKey {
                case sha
                case type = "type"
            }
        }
        public var ref: String
        public var object: Object
    }

    public struct TreeEntry: Codable, Equatable, Sendable {
        public var path: String
        public var mode: String
        public var type: String
        public var content: String?

        public init(path: String, content: String, mode: String = "100644", type: String = "blob") {
            self.path = path
            self.mode = mode
            self.type = type
            self.content = content
        }
    }

    public struct CreateTreeRequest: Codable, Equatable, Sendable {
        public var baseTree: String
        public var tree: [TreeEntry]

        enum CodingKeys: String, CodingKey {
            case baseTree = "base_tree"
            case tree
        }

        public init(baseTree: String, tree: [TreeEntry]) {
            self.baseTree = baseTree
            self.tree = tree
        }
    }

    public struct Tree: Codable, Equatable, Sendable {
        public var sha: String
    }

    public struct CommitRequest: Codable, Equatable, Sendable {
        public struct Committer: Codable, Equatable, Sendable {
            public var name: String
            public var email: String
            public init(name: String, email: String) {
                self.name = name
                self.email = email
            }
        }
        public var message: String
        public var tree: String
        public var parents: [String]
        public var committer: Committer?

        public init(message: String, tree: String, parents: [String], committer: Committer? = nil) {
            self.message = message
            self.tree = tree
            self.parents = parents
            self.committer = committer
        }
    }

    public struct Commit: Codable, Equatable, Sendable {
        public var sha: String
    }

    public struct RefRequest: Codable, Equatable, Sendable {
        public var ref: String
        public var sha: String
        public init(ref: String, sha: String) {
            self.ref = ref
            self.sha = sha
        }
    }

    public struct WorkflowRun: Codable, Equatable, Sendable, Identifiable {
        public var id: Int
        public var status: String?
        public var conclusion: String?
        public var headBranch: String?
        public var headSha: String?
        public var displayTitle: String?
        public var runNumber: Int?
        public var createdAt: Date?
        public var updatedAt: Date?
        public var htmlUrl: String?

        enum CodingKeys: String, CodingKey {
            case id, status, conclusion
            case headBranch = "head_branch"
            case headSha = "head_sha"
            case displayTitle = "display_title"
            case runNumber = "run_number"
            case createdAt = "created_at"
            case updatedAt = "updated_at"
            case htmlUrl = "html_url"
        }

        public var isFinished: Bool { status == "completed" }
        public var succeeded: Bool { conclusion == "success" }
    }

    public struct WorkflowRunsPage: Codable, Equatable, Sendable {
        public var totalCount: Int?
        public var workflowRuns: [WorkflowRun]

        enum CodingKeys: String, CodingKey {
            case totalCount = "total_count"
            case workflowRuns = "workflow_runs"
        }
    }

    public struct WorkflowStep: Codable, Equatable, Sendable, Identifiable {
        public var name: String
        public var status: String?
        public var conclusion: String?
        public var number: Int

        public var id: Int { number }
    }

    public struct WorkflowJob: Codable, Equatable, Sendable, Identifiable {
        public var id: Int
        public var name: String
        public var status: String?
        public var conclusion: String?
        public var steps: [WorkflowStep]?
        public var startedAt: Date?
        public var completedAt: Date?

        enum CodingKeys: String, CodingKey {
            case id, name, status, conclusion, steps
            case startedAt = "started_at"
            case completedAt = "completed_at"
        }
    }

    public struct JobsPage: Codable, Equatable, Sendable {
        public var jobs: [WorkflowJob]
    }

    public struct Artifact: Codable, Equatable, Sendable, Identifiable {
        public var id: Int
        public var name: String
        public var sizeInBytes: Int
        public var expired: Bool
        public var createdAt: Date?
        public var expiredAt: Date?

        enum CodingKeys: String, CodingKey {
            case id, name, expired
            case sizeInBytes = "size_in_bytes"
            case createdAt = "created_at"
            case expiredAt = "expired_at"
        }
    }

    public struct ArtifactsPage: Codable, Equatable, Sendable {
        public var totalCount: Int?
        public var artifacts: [Artifact]

        enum CodingKeys: String, CodingKey {
            case totalCount = "total_count"
            case artifacts
        }
    }

    public struct DispatchRequest: Codable, Equatable, Sendable {
        public var eventType: String
        public var clientPayload: [String: String]

        enum CodingKeys: String, CodingKey {
            case eventType = "event_type"
            case clientPayload = "client_payload"
        }
    }
}

/// What the client throws: HTTP status with a message the UI can show, or a
/// transport problem. The token is never included.
public enum GitHubError: Error, Equatable, Sendable {
    case notFound
    case unauthorized
    case forbidden(String)
    case rateLimited(resetEpoch: Int?)
    case server(status: Int, message: String)
    case transport(String)
    case decoding(String)

    public var message: String {
        switch self {
        case .notFound:
            return "Not found on GitHub."
        case .unauthorized:
            return "GitHub rejected the token. Check it in Settings."
        case .forbidden(let detail):
            return "GitHub refused: \(detail)"
        case .rateLimited(let reset):
            if let reset {
                let date = Date(timeIntervalSince1970: TimeInterval(reset))
                return "GitHub rate limit reached; try again after \(date.formatted(date: .omitted, time: .shortened))."
            }
            return "GitHub rate limit reached; try again later."
        case .server(let status, let message):
            return "GitHub error \(status): \(message)"
        case .transport(let detail):
            return "Network problem: \(detail)"
        case .decoding(let detail):
            return "Unexpected GitHub response: \(detail)"
        }
    }
}
