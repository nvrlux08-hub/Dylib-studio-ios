import Foundation

/// `dylibstudio/manifest.json`: everything the build script on the macOS runner
/// needs, written by the app before every dispatch and checked by `build.sh`.
/// Versioned so a runner can refuse a manifest it does not understand.
public struct BuildManifest: Codable, Equatable, Sendable {
    public static let currentSchema = 1

    public var schema: Int
    /// Unique id of this build; the branch, run lookup and artifact name carry it.
    public var buildId: String
    public var projectName: String
    public var bundleIdentifier: String
    public var language: SourceLanguage
    /// Source file names relative to the payload root (`src/…`).
    public var sources: [String]
    /// Header file names relative to the payload root (`src/…`).
    public var headers: [String]
    public var settings: BuildSettings

    public init(
        schema: Int = BuildManifest.currentSchema,
        buildId: String,
        projectName: String,
        bundleIdentifier: String,
        language: SourceLanguage,
        sources: [String],
        headers: [String],
        settings: BuildSettings
    ) {
        self.schema = schema
        self.buildId = buildId
        self.projectName = projectName
        self.bundleIdentifier = bundleIdentifier
        self.language = language
        self.sources = sources
        self.headers = headers
        self.settings = settings
    }

    /// A manifest the runner can build: known schema, at least one source.
    public func runnerReadyProblems() -> [String] {
        var problems: [String] = []
        if schema != BuildManifest.currentSchema {
            problems.append("The runner understands manifest schema \(BuildManifest.currentSchema), not \(schema).")
        }
        if sources.isEmpty {
            problems.append("The manifest lists no sources.")
        }
        return problems
    }
}

/// What the runner reports back alongside the dylib, in `metadata.json`.
public struct BuildReport: Codable, Equatable, Sendable {
    public var buildId: String
    public var success: Bool
    /// "Apple clang version …" as `clang --version` printed it.
    public var compilerVersion: String
    /// The SDK path the build used.
    public var sdkPath: String
    public var sdkVersion: String
    public var outputName: String
    public var sizeBytes: Int
    /// `file` output for the dylib.
    public var fileDescription: String
    /// `otool -L` lines, first line included.
    public var linkedLibraries: [String]
    /// `otool -hv` header lines.
    public var machOHeaders: [String]
    /// `codesign -dv` output (ad-hoc by default).
    public var signingInfo: String
    /// The diagnostics clang printed on stderr, one per line.
    public var diagnostics: [String]
    public var durationSeconds: Double
    /// `xcodebuild -version` first line, e.g. "Xcode 26.2".
    public var xcodeVersion: String?

    public init(
        buildId: String,
        success: Bool,
        compilerVersion: String,
        sdkPath: String,
        sdkVersion: String,
        outputName: String,
        sizeBytes: Int,
        fileDescription: String,
        linkedLibraries: [String],
        machOHeaders: [String],
        signingInfo: String,
        diagnostics: [String],
        durationSeconds: Double,
        xcodeVersion: String? = nil
    ) {
        self.buildId = buildId
        self.success = success
        self.compilerVersion = compilerVersion
        self.sdkPath = sdkPath
        self.sdkVersion = sdkVersion
        self.outputName = outputName
        self.sizeBytes = sizeBytes
        self.fileDescription = fileDescription
        self.linkedLibraries = linkedLibraries
        self.machOHeaders = machOHeaders
        self.signingInfo = signingInfo
        self.diagnostics = diagnostics
        self.durationSeconds = durationSeconds
        self.xcodeVersion = xcodeVersion
    }
}
