import Foundation

/// A careful ZIP reader over the central directory: entries stored or
/// deflated, sizes checked against the directory before any allocation, entry
/// counts and names bounded, CRC-32 verified after extraction. It unpacks the
/// artifact archives the GitHub Actions API returns and Dylib Studio project
/// exports.
public struct ZipArchive {
    public struct Entry: Equatable, Sendable {
        public var name: String
        public var compressionMethod: UInt16
        public var compressedSize: Int
        public var uncompressedSize: Int
        public var crc32: UInt32
        public var localHeaderOffset: Int
    }

    public struct Limits: Equatable, Sendable {
        public var maxEntries: Int
        public var maxNameBytes: Int
        public var maxTotalUncompressedBytes: Int
        public init(
            maxEntries: Int = 4096,
            maxNameBytes: Int = 512,
            maxTotalUncompressedBytes: Int = 512 * 1024 * 1024
        ) {
            self.maxEntries = maxEntries
            self.maxNameBytes = maxNameBytes
            self.maxTotalUncompressedBytes = maxTotalUncompressedBytes
        }
    }

    public enum ZipError: Swift.Error, Equatable {
        case notAZip
        case truncated
        case tooManyEntries
        case nameTooLong
        case totalTooLarge
        case unsupportedCompression(UInt16)
        case corruptEntry(String)
        case crcMismatch(String)
    }

    public let entries: [Entry]
    let data: Data
    let limits: Limits

    /// Parses the central directory of `data`.
    public init(data: Data, limits: Limits = Limits()) throws {
        self.data = data
        self.limits = limits
        let eocd = try Self.findEOCD(data)
        let entryCount = Int(Self.read16(data, eocd + 10))
        let directorySize = Int(Self.read32(data, eocd + 12))
        let directoryOffset = Int(Self.read32(data, eocd + 16))
        guard entryCount <= limits.maxEntries else { throw ZipError.tooManyEntries }
        guard directoryOffset >= 0, directorySize >= 0,
            directoryOffset + directorySize <= data.count
        else { throw ZipError.truncated }

        var entries: [Entry] = []
        var offset = directoryOffset
        for _ in 0..<entryCount {
            guard offset + 46 <= data.count, Self.read32(data, offset) == 0x0201_4B50 else {
                throw ZipError.truncated
            }
            let method = Self.read16(data, offset + 10)
            let crc = Self.read32(data, offset + 16)
            let compressed = Int(Self.read32(data, offset + 20))
            let uncompressed = Int(Self.read32(data, offset + 24))
            let nameLength = Int(Self.read16(data, offset + 28))
            let extraLength = Int(Self.read16(data, offset + 30))
            let commentLength = Int(Self.read16(data, offset + 32))
            let localOffset = Int(Self.read32(data, offset + 42))
            guard nameLength <= limits.maxNameBytes else { throw ZipError.nameTooLong }
            guard offset + 46 + nameLength <= data.count else { throw ZipError.truncated }
            let nameData = data[(offset + 46)..<(offset + 46 + nameLength)]
            guard let name = String(data: nameData, encoding: .utf8) else {
                throw ZipError.corruptEntry("entry name is not UTF-8")
            }
            entries.append(
                Entry(
                    name: name,
                    compressionMethod: method,
                    compressedSize: compressed,
                    uncompressedSize: uncompressed,
                    crc32: crc,
                    localHeaderOffset: localOffset
                ))
            offset += 46 + nameLength + extraLength + commentLength
        }
        let total = entries.reduce(0) { $0 + $1.uncompressedSize }
        guard total <= limits.maxTotalUncompressedBytes else { throw ZipError.totalTooLarge }
        self.entries = entries
    }

    /// Reads one entry fully, verifying its CRC-32.
    public func read(_ entry: Entry) throws -> Data {
        let offset = entry.localHeaderOffset
        guard offset + 30 <= data.count, Self.read32(data, offset) == 0x0403_4B50 else {
            throw ZipError.truncated
        }
        let nameLength = Int(Self.read16(data, offset + 26))
        let extraLength = Int(Self.read16(data, offset + 28))
        let start = offset + 30 + nameLength + extraLength
        guard start + entry.compressedSize <= data.count else { throw ZipError.truncated }
        let payload = data[start..<(start + entry.compressedSize)]

        let raw: Data
        switch entry.compressionMethod {
        case 0:
            raw = Data(payload)
        case 8:
            raw = try Inflate.inflate(Data(payload), maxOutput: limits.maxTotalUncompressedBytes)
        default:
            throw ZipError.unsupportedCompression(entry.compressionMethod)
        }
        guard raw.count == entry.uncompressedSize else {
            throw ZipError.corruptEntry(entry.name)
        }
        guard CRC32.checksum(raw) == entry.crc32 else {
            throw ZipError.crcMismatch(entry.name)
        }
        return raw
    }

    /// All regular files of the archive as `name → contents`, directories skipped.
    public func readAllFiles() throws -> [String: Data] {
        var result: [String: Data] = [:]
        for entry in entries where !entry.name.hasSuffix("/") {
            result[entry.name] = try read(entry)
        }
        return result
    }

    static func findEOCD(_ data: Data) throws -> Int {
        // The end record is last, its comment at most 64 KiB.
        guard data.count >= 22 else { throw ZipError.notAZip }
        let floor = max(0, data.count - 22 - 65535)
        var offset = data.count - 22
        while offset >= floor {
            if Self.read32(data, offset) == 0x0605_4B50 {
                return offset
            }
            offset -= 1
        }
        throw ZipError.notAZip
    }

    static func read16(_ data: Data, _ offset: Int) -> UInt16 {
        precondition(offset + 2 <= data.count)
        return UInt16(data[offset]) | (UInt16(data[offset + 1]) << 8)
    }

    static func read32(_ data: Data, _ offset: Int) -> UInt32 {
        precondition(offset + 4 <= data.count)
        return UInt32(data[offset]) | (UInt32(data[offset + 1]) << 8) | (UInt32(data[offset + 2]) << 16)
            | (UInt32(data[offset + 3]) << 24)
    }
}

/// CRC-32 (IEEE 802.3, as ZIP uses).
public enum CRC32 {
    static let table: [UInt32] = {
        (0..<256).map { index -> UInt32 in
            var value = UInt32(index)
            for _ in 0..<8 {
                value = (value & 1) == 1 ? (0xEDB8_8320 ^ (value >> 1)) : (value >> 1)
            }
            return value
        }
    }()

    public static func checksum(_ data: Data) -> UInt32 {
        var value: UInt32 = 0xFFFF_FFFF
        for byte in data {
            value = table[Int((value ^ UInt32(byte)) & 0xFF)] ^ (value >> 8)
        }
        return value ^ 0xFFFF_FFFF
    }
}
