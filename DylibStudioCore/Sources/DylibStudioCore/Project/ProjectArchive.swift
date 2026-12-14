import Foundation

/// A whole project in one portable JSON document: metadata, sources, headers
/// and build settings. Import and export are this file, so a project moves
/// between devices (or into version control) as a single artifact the app
/// writes and reads through the document picker.
public struct ProjectArchive: Codable, Equatable, Sendable {
    public static let currentSchema = 1
    public static let fileExtension = "dylibproj"

    public var schema: Int
    public var exportedAt: Date
    public var project: Project

    public init(schema: Int = ProjectArchive.currentSchema, exportedAt: Date = Date(), project: Project) {
        self.schema = schema
        self.exportedAt = exportedAt
        self.project = project
    }

    public func encoded() throws -> Data {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        encoder.dateEncodingStrategy = .iso8601
        return try encoder.encode(self)
    }

    public static func decode(_ data: Data) throws -> ProjectArchive {
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        let archive = try decoder.decode(ProjectArchive.self, from: data)
        guard archive.schema == currentSchema else {
            throw ArchiveError.unsupportedSchema(archive.schema)
        }
        return archive
    }

    public enum ArchiveError: Error, Equatable {
        case unsupportedSchema(Int)
    }
}
