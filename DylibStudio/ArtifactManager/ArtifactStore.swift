import Foundation
import DylibStudioCore

/// One completed build on disk: the dylib, the runner's report, the log and
/// the manifest it was built from. The index is a JSON file next to them.
struct StoredArtifact: Codable, Equatable, Identifiable {
    var id: String { buildId }
    var buildId: String
    var runId: Int
    var runURL: String?
    var projectName: String
    var outputName: String
    var createdAt: Date
    var sizeBytes: Int
    var sdkVersion: String
    var deploymentTarget: String
    var architecture: String
    var configuration: String
    var compilerVersion: String
    var signingInfo: String
    var linkedLibraries: [String]
    var installName: String?
    var minimumOS: String?
    var platformLabel: String?
    var totalDuration: Double
    var report: BuildReport?
}

struct ArtifactStore {
    var root: URL {
        FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("Artifacts", isDirectory: true)
    }

    func prepareWorkspace() {
        try? FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    }

    func folder(for buildId: String) -> URL {
        root.appendingPathComponent(buildId, isDirectory: true)
    }

    func dylibURL(for artifact: StoredArtifact) -> URL {
        folder(for: artifact.buildId).appendingPathComponent(artifact.outputName)
    }

    func logURL(for artifact: StoredArtifact) -> URL {
        folder(for: artifact.buildId).appendingPathComponent("build.log")
    }

    func loadAll() -> [StoredArtifact] {
        let fm = FileManager.default
        guard let items = try? fm.contentsOfDirectory(at: root, includingPropertiesForKeys: nil) else {
            return []
        }
        var artifacts: [StoredArtifact] = []
        for folder in items {
            let indexURL = folder.appendingPathComponent("artifact.json")
            if let data = try? Data(contentsOf: indexURL),
                let artifact = try? JSONDecoder().decode(StoredArtifact.self, from: data)
            {
                artifacts.append(artifact)
            }
        }
        return artifacts.sorted { $0.createdAt > $1.createdAt }
    }

    /// Saves a verified build and records what it is.
    @discardableResult
    func save(receipt: ArtifactReceipt) -> StoredArtifact {
        let folder = folder(for: receipt.buildId)
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        try? receipt.dylib.write(to: folder.appendingPathComponent(receipt.outputName), options: .atomic)
        try? receipt.remoteLog.data(using: .utf8)?
            .write(to: folder.appendingPathComponent("build.log"), options: .atomic)
        if let report = try? JSONEncoder().encode(receipt.report) {
            try? report.write(to: folder.appendingPathComponent("metadata.json"), options: .atomic)
        }

        let slice = receipt.machO.slices.first
        let artifact = StoredArtifact(
            buildId: receipt.buildId,
            runId: receipt.runId,
            runURL: receipt.runURL,
            projectName: receipt.projectName,
            outputName: receipt.outputName,
            createdAt: Date(),
            sizeBytes: receipt.dylib.count,
            sdkVersion: receipt.report.sdkVersion,
            deploymentTarget: receipt.settings.deploymentTarget,
            architecture: receipt.settings.architecture.rawValue,
            configuration: receipt.settings.configuration.displayName,
            compilerVersion: receipt.report.compilerVersion,
            signingInfo: receipt.report.signingInfo,
            linkedLibraries: receipt.report.linkedLibraries,
            installName: slice?.installName,
            minimumOS: slice?.minimumOS,
            platformLabel: slice?.platformLabel,
            totalDuration: receipt.totalDuration,
            report: receipt.report
        )
        if let data = try? JSONEncoder().encode(artifact) {
            try? data.write(to: folder.appendingPathComponent("artifact.json"), options: .atomic)
        }
        return artifact
    }

    func delete(_ artifact: StoredArtifact) {
        try? FileManager.default.removeItem(at: folder(for: artifact.buildId))
    }

    func logText(for artifact: StoredArtifact) -> String {
        (try? String(contentsOf: logURL(for: artifact), encoding: .utf8)) ?? ""
    }
}
