import Foundation

/// The language a project's sources are written in. It decides which compiler
/// driver the build script calls and which template fills a new project.
public enum SourceLanguage: String, Codable, Sendable, CaseIterable, Identifiable {
    case c = "c"
    case cpp = "c++"
    case objectiveC = "objective-c"
    case objectiveCpp = "objective-c++"
    case swift = "swift"

    public var id: String { rawValue }

    public var displayName: String {
        switch self {
        case .c: "C"
        case .cpp: "C++"
        case .objectiveC: "Objective-C"
        case .objectiveCpp: "Objective-C++"
        case .swift: "Swift"
        }
    }

    /// File extension for a new source file of this language.
    public var sourceExtension: String {
        switch self {
        case .c: "c"
        case .cpp: "cpp"
        case .objectiveC: "m"
        case .objectiveCpp: "mm"
        case .swift: "swift"
        }
    }

    public var usesClangDriver: Bool { self != .swift }
}

/// What a file inside a project is.
public enum ProjectFileRole: String, Codable, Sendable {
    case source
    case header
}

/// One file of a project: name, role and contents. Small enough to keep the
/// whole project in memory; the store writes each file to disk separately.
public struct ProjectFile: Codable, Equatable, Sendable, Identifiable {
    public var id: UUID
    public var name: String
    public var role: ProjectFileRole
    public var contents: String

    public init(id: UUID = UUID(), name: String, role: ProjectFileRole, contents: String) {
        self.id = id
        self.name = name
        self.role = role
        self.contents = contents
    }
}

/// A dylib project: its metadata, files and build settings. Codable so a whole
/// project round-trips through `dylibstudio-project.json` for import/export.
public struct Project: Codable, Equatable, Sendable, Identifiable {
    public var id: UUID
    public var name: String
    /// Reverse-DNS style identifier recorded in build metadata.
    public var bundleIdentifier: String
    public var summary: String
    public var language: SourceLanguage
    public var files: [ProjectFile]
    public var settings: BuildSettings
    public var createdAt: Date
    public var updatedAt: Date

    public init(
        id: UUID = UUID(),
        name: String,
        bundleIdentifier: String,
        summary: String = "",
        language: SourceLanguage,
        files: [ProjectFile],
        settings: BuildSettings,
        createdAt: Date = Date(),
        updatedAt: Date = Date()
    ) {
        self.id = id
        self.name = name
        self.bundleIdentifier = bundleIdentifier
        self.summary = summary
        self.language = language
        self.files = files
        self.settings = settings
        self.createdAt = createdAt
        self.updatedAt = updatedAt
    }

    public var sourceFiles: [ProjectFile] { files.filter { $0.role == .source } }
    public var headerFiles: [ProjectFile] { files.filter { $0.role == .header } }

    /// Checks run before a build is dispatched. Returns human-readable problems,
    /// empty when the project can build.
    public func validationProblems() -> [String] {
        var problems: [String] = []
        let trimmedName = name.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmedName.isEmpty {
            problems.append("The project needs a name.")
        }
        if sourceFiles.isEmpty {
            problems.append("The project needs at least one source file.")
        }
        if bundleIdentifier.trimmingCharacters(in: .whitespaces).isEmpty {
            problems.append("The project needs a bundle identifier.")
        }
        if !settings.outputName.hasSuffix(".dylib") {
            problems.append("The output file name must end in .dylib.")
        }
        let allowed = CharacterSet(charactersIn: "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")
        if settings.outputName.unicodeScalars.contains(where: { !allowed.contains($0) }) {
            problems.append("The output file name contains unsupported characters.")
        }
        if !Self.isVersionText(settings.deploymentTarget) {
            problems.append("The deployment target must look like a version, e.g. 16.0.")
        }
        for file in files {
            if file.name.isEmpty || file.name.contains("/") || file.name.contains("..") {
                problems.append("A file name is not usable: \"\(file.name)\".")
            }
        }
        return problems
    }
    /// "16.0"-style text: one or two dot-separated numbers of at most two digits.
    static func isVersionText(_ text: String) -> Bool {
        let parts = text.split(separator: ".", omittingEmptySubsequences: false)
        guard (1...2).contains(parts.count) else { return false }
        return parts.allSatisfy { part in
            (1...2).contains(part.utf8.count) && part.utf8.allSatisfy { $0 >= 0x30 && $0 <= 0x39 }
        }
    }
}

extension ProjectFile {
    /// A usable file name: no path separators, no traversal.
    static let namePattern = try! NSRegularExpression(pattern: "^[A-Za-z0-9._+-]+$")
}
