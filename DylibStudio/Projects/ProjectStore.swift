import Foundation
import DylibStudioCore

/// Projects on disk: one folder per project in Application Support, with the
/// archive document as the source of truth and a mirrored `src/` tree so
/// projects are also readable outside the app.
struct ProjectStore {
    struct Failure: Error {}

    var root: URL {
        FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("Projects", isDirectory: true)
    }

    func prepareWorkspace() {
        try? FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    }

    func loadAll() -> [Project] {
        let fm = FileManager.default
        guard let items = try? fm.contentsOfDirectory(at: root, includingPropertiesForKeys: nil) else {
            return []
        }
        var projects: [Project] = []
        for folder in items {
            let archiveURL = folder.appendingPathComponent("project.dylibproj")
            if let data = try? Data(contentsOf: archiveURL),
                let archive = try? ProjectArchive.decode(data)
            {
                projects.append(archive.project)
            }
        }
        return projects.sorted { $0.updatedAt > $1.updatedAt }
    }

    func save(_ project: Project) {
        let folder = root.appendingPathComponent(project.id.uuidString, isDirectory: true)
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)

        // The canonical document.
        if let data = try? ProjectArchive(project: project).encoded() {
            try? data.write(to: folder.appendingPathComponent("project.dylibproj"), options: .atomic)
        }

        // A plain sources tree, kept in step with the document.
        let src = folder.appendingPathComponent("src", isDirectory: true)
        try? FileManager.default.removeItem(at: src)
        try? FileManager.default.createDirectory(at: src, withIntermediateDirectories: true)
        for file in project.files {
            try? file.contents.data(using: .utf8)?
                .write(to: src.appendingPathComponent(file.name), options: .atomic)
        }
    }

    func delete(_ project: Project) {
        let folder = root.appendingPathComponent(project.id.uuidString)
        try? FileManager.default.removeItem(at: folder)
    }
}
