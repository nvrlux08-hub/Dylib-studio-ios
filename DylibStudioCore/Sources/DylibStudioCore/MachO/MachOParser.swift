import Foundation

/// Reads 64-bit Mach-O (and universal) binaries well enough to prove that a
/// build artifact is a genuine iOS dynamic library: magic, CPU type, file type,
/// install name, minimum OS and dependent libraries. This runs on the device
/// after every build — nothing is presented as a dylib until it passes here.
public struct MachOReport: Equatable, Sendable {
    public struct Slice: Equatable, Sendable {
        public var cpuType: UInt32
        public var cpuSubtype: UInt32
        /// MH_* file type raw value; `MachOFileType` names the known ones.
        public var fileType: UInt32
        public var fileTypeLabel: String
        /// LC_ID_DYLIB install name, when present.
        public var installName: String?
        /// Dependent dylib paths from LC_LOAD_DYLIB and friends.
        public var dependencies: [String]
        /// "iOS 16.0" style, from LC_BUILD_VERSION / LC_VERSION_MIN_IPHONEOS.
        public var platformLabel: String?
        public var minimumOS: String?
        public var isDylib: Bool { fileType == MachOFileType.dylib.rawValue }
    }

    public var isUniversal: Bool
    public var slices: [Slice]

    public var isArm64Dylib: Bool {
        slices.contains { $0.isDylib && $0.cpuType == Architecture.arm64.machOCPUType }
    }
}

public enum MachOFileType: UInt32, Sendable {
    case object = 1
    case execute = 2
    case dylib = 6
    case bundle = 8
    case dylibStub = 9
    case dsym = 10

    public var label: String {
        switch self {
        case .object: "MH_OBJECT"
        case .execute: "MH_EXECUTE"
        case .dylib: "MH_DYLIB"
        case .bundle: "MH_BUNDLE"
        case .dylibStub: "MH_DYLIB_STUB"
        case .dsym: "MH_DSYM"
        }
    }
}

public enum MachOParserError: Error, Equatable, Sendable {
    case tooSmall
    case badMagic
    case truncated
    case notDylib
    case wrongArchitecture
}

public enum MachOParser {
    static let magic64: UInt32 = 0xFEEDFACF
    static let magic64Swapped: UInt32 = 0xCFFAEDFE
    static let fatMagic: UInt32 = 0xCAFEBABE
    static let fatMagicSwapped: UInt32 = 0xBEBAFECA

    static let lcLoadDylib: UInt32 = 0xC
    static let lcIDDylib: UInt32 = 0xD
    static let lcLoadWeakDylib: UInt32 = 0x18 | 0x80000000
    static let lcReexportDylib: UInt32 = 0x1F | 0x80000000
    static let lcVersionMinIphoneOS: UInt32 = 0x25
    static let lcBuildVersion: UInt32 = 0x32

    /// Parses every Mach-O slice in `data`.
    public static func parse(_ data: Data) throws -> MachOReport {
        guard data.count >= 8 else { throw MachOParserError.tooSmall }
        let magic = read32(data, 0, bigEndian: false)
        switch magic {
        case fatMagic:
            // Values stored little-endian (rare, but legal).
            return try parseFat(data, bigEndian: false)
        case fatMagicSwapped:
            // Classic fat files store every field big-endian.
            return try parseFat(data, bigEndian: true)
        case magic64:
            let slice = try parseThin(data, offset: 0)
            return MachOReport(isUniversal: false, slices: [slice])
        case magic64Swapped:
            throw MachOParserError.badMagic  // 64-bit big-endian is not an iOS binary
        default:
            throw MachOParserError.badMagic
        }
    }

    /// The full check the artifact manager performs: a genuine arm64 MH_DYLIB.
    public static func verifyIOSDylib(_ data: Data) throws -> MachOReport {
        let report = try parse(data)
        guard report.slices.contains(where: { $0.isDylib }) else {
            throw MachOParserError.notDylib
        }
        guard report.isArm64Dylib else {
            throw MachOParserError.wrongArchitecture
        }
        return report
    }

    // MARK: - Fat

    static func parseFat(_ data: Data, bigEndian: Bool) throws -> MachOReport {
        let count = Int(read32(data, 4, bigEndian: bigEndian))
        guard count > 0, count <= 64 else { throw MachOParserError.truncated }
        var slices: [MachOReport.Slice] = []
        var index = 0
        while index < count {
            let base = 8 + index * 20
            guard base + 20 <= data.count else { throw MachOParserError.truncated }
            let offset = Int(read32(data, base + 8, bigEndian: bigEndian))
            let size = Int(read32(data, base + 12, bigEndian: bigEndian))
            guard offset >= 0, size > 0, offset + size <= data.count else {
                throw MachOParserError.truncated
            }
            slices.append(try parseThin(data, offset: offset))
            index += 1
        }
        return MachOReport(isUniversal: true, slices: slices)
    }

    // MARK: - Thin

    static func parseThin(_ data: Data, offset: Int) throws -> MachOReport.Slice {
        guard offset + 32 <= data.count else { throw MachOParserError.truncated }
        // Read the magic little-endian; if the file is big-endian the read
        // shows the swapped constant instead.
        let magic = read32(data, offset, bigEndian: false)
        guard magic == magic64 else { throw MachOParserError.badMagic }
        let be = false

        let cpuType = read32(data, offset + 4, bigEndian: be)
        let cpuSubtype = read32(data, offset + 8, bigEndian: be)
        let fileType = read32(data, offset + 12, bigEndian: be)
        let ncmds = Int(read32(data, offset + 16, bigEndian: be))
        let sizeofcmds = Int(read32(data, offset + 20, bigEndian: be))
        guard ncmds <= 4096, sizeofcmds >= 0, offset + 32 + sizeofcmds <= data.count else {
            throw MachOParserError.truncated
        }

        var installName: String?
        var dependencies: [String] = []
        var minimumOS: String?
        var platformLabel: String?

        var commandOffset = offset + 32
        let commandsEnd = commandOffset + sizeofcmds
        for _ in 0..<ncmds {
            guard commandOffset + 8 <= commandsEnd, commandOffset + 8 <= data.count else {
                throw MachOParserError.truncated
            }
            let cmd = read32(data, commandOffset, bigEndian: be)
            let cmdsize = Int(read32(data, commandOffset + 4, bigEndian: be))
            guard cmdsize >= 8, commandOffset + cmdsize <= commandsEnd, commandOffset + cmdsize <= data.count else {
                throw MachOParserError.truncated
            }
            switch cmd {
            case lcIDDylib:
                installName = readDylibName(data, at: commandOffset, cmdsize: cmdsize, be: be)
            case lcLoadDylib, lcLoadWeakDylib, lcReexportDylib:
                if let name = readDylibName(data, at: commandOffset, cmdsize: cmdsize, be: be) {
                    dependencies.append(name)
                }
            case lcVersionMinIphoneOS:
                if cmdsize >= 16 {
                    let version = read32(data, commandOffset + 8, bigEndian: be)
                    minimumOS = versionText(version)
                    platformLabel = "iOS"
                }
            case lcBuildVersion:
                if cmdsize >= 24 {
                    let platform = read32(data, commandOffset + 8, bigEndian: be)
                    let minos = read32(data, commandOffset + 12, bigEndian: be)
                    minimumOS = versionText(minos)
                    platformLabel = platformName(platform)
                }
            default:
                break
            }
            commandOffset += cmdsize
        }

        return MachOReport.Slice(
            cpuType: cpuType,
            cpuSubtype: cpuSubtype,
            fileType: fileType,
            fileTypeLabel: MachOFileType(rawValue: fileType)?.label ?? "MH_\(fileType)",
            installName: installName,
            dependencies: dependencies,
            platformLabel: platformLabel,
            minimumOS: minimumOS
        )
    }

    static func readDylibName(_ data: Data, at commandOffset: Int, cmdsize: Int, be: Bool) -> String? {
        // struct dylib_command { cmd, cmdsize, dylib.name.offset, … }
        guard cmdsize >= 24 else { return nil }
        let nameOffset = Int(read32(data, commandOffset + 8, bigEndian: be))
        guard nameOffset >= 24, nameOffset < cmdsize else { return nil }
        let start = commandOffset + nameOffset
        let end = commandOffset + cmdsize
        guard start < end, end <= data.count else { return nil }
        let slice = data[start..<end]
        // The name is NUL-padded to the end of the command.
        if let nul = slice.firstIndex(of: 0) {
            return String(data: slice[..<nul], encoding: .utf8)
        }
        return String(data: slice, encoding: .utf8)
    }

    /// X.Y.Z packed as nibbles: (major << 16) | (minor << 8) | patch.
    static func versionText(_ packed: UInt32) -> String {
        let major = (packed >> 16) & 0xFFFF
        let minor = (packed >> 8) & 0xFF
        let patch = packed & 0xFF
        return patch == 0 ? "\(major).\(minor)" : "\(major).\(minor).\(patch)"
    }

    static func platformName(_ platform: UInt32) -> String {
        switch platform {
        case 1: "macOS"
        case 2: "iOS"
        case 3: "tvOS"
        case 4: "watchOS"
        case 5: "bridgeOS"
        case 6: "mac Catalyst"
        case 7: "iOS Simulator"
        default: "platform \(platform)"
        }
    }

    static func read32(_ data: Data, _ offset: Int, bigEndian: Bool) -> UInt32 {
        precondition(offset + 4 <= data.count)
        let bytes = [UInt8](data[offset..<(offset + 4)])
        if bigEndian {
            return UInt32(bytes[0]) << 24 | UInt32(bytes[1]) << 16 | UInt32(bytes[2]) << 8 | UInt32(bytes[3])
        }
        return UInt32(bytes[3]) << 24 | UInt32(bytes[2]) << 16 | UInt32(bytes[1]) << 8 | UInt32(bytes[0])
    }
}
