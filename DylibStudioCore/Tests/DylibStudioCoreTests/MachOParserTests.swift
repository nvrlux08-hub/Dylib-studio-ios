import Foundation
import XCTest

@testable import DylibStudioCore

/// Builds Mach-O byte streams the way a linker would lay them out, then
/// checks the parser's answers — and its refusals.
final class MachOParserTests: XCTestCase {

    func append32(_ data: inout Data, _ value: UInt32) {
        data.append(UInt8(value & 0xFF))
        data.append(UInt8((value >> 8) & 0xFF))
        data.append(UInt8((value >> 16) & 0xFF))
        data.append(UInt8((value >> 24) & 0xFF))
    }

    func dylibCommand(_ cmd: UInt32, name: String) -> Data {
        var payload = Data()
        let raw = Array(name.utf8) + [0]
        var size = 24 + raw.count
        let padding = (4 - size % 4) % 4
        size += padding
        append32(&payload, cmd)
        append32(&payload, UInt32(size))
        append32(&payload, 24)  // name offset
        append32(&payload, 0)  // timestamp
        append32(&payload, 0)  // current version
        append32(&payload, 0)  // compatibility version
        payload.append(contentsOf: raw)
        payload.append(contentsOf: [UInt8](repeating: 0, count: padding))
        return payload
    }

    func thinDylib(
        cpuType: UInt32 = 0x0100_000C,
        fileType: UInt32 = 6,
        minos: UInt32 = 0x0010_0000,  // 16.0
        platform: UInt32 = 2,  // iOS
        installName: String = "@rpath/libAlpha.dylib",
        dependencies: [String] = ["/usr/lib/libSystem.B.dylib"]
    ) -> Data {
        var commands = Data()
        // LC_BUILD_VERSION
        append32(&commands, 0x32)
        append32(&commands, 24)
        append32(&commands, platform)
        append32(&commands, minos)
        append32(&commands, 0x001A_0200)  // sdk 26.2
        append32(&commands, 0)  // ntools
        commands.append(dylibCommand(0xD, name: installName))
        for dependency in dependencies {
            commands.append(dylibCommand(0xC, name: dependency))
        }

        var data = Data()
        append32(&data, 0xFEEDFACF)  // MH_MAGIC_64, little-endian
        append32(&data, cpuType)
        append32(&data, 0)  // cpusubtype
        append32(&data, fileType)
        append32(&data, UInt32(2 + dependencies.count))  // ncmds
        append32(&data, UInt32(commands.count))
        append32(&data, 0x0010_0085)  // flags
        append32(&data, 0)  // reserved
        data.append(commands)
        data.append(Data(repeating: 0x90, count: 64))  // pretend code
        return data
    }

    func testParsesAThinArm64Dylib() throws {
        let data = thinDylib()
        let report = try MachOParser.parse(data)
        XCTAssertFalse(report.isUniversal)
        XCTAssertEqual(report.slices.count, 1)
        let slice = try XCTUnwrap(report.slices.first)
        XCTAssertEqual(slice.cpuType, 0x0100_000C)
        XCTAssertTrue(slice.isDylib)
        XCTAssertEqual(slice.fileTypeLabel, "MH_DYLIB")
        XCTAssertEqual(slice.installName, "@rpath/libAlpha.dylib")
        XCTAssertEqual(slice.dependencies, ["/usr/lib/libSystem.B.dylib"])
        XCTAssertEqual(slice.platformLabel, "iOS")
        XCTAssertEqual(slice.minimumOS, "16.0")
        XCTAssertTrue(report.isArm64Dylib)
    }

    func testVerifyAcceptsTheFixtureDylib() throws {
        let data = try XCTUnwrap(Data(base64Encoded: GeneratedFixtures.fixtureDylibBase64))
        let report = try MachOParser.verifyIOSDylib(data)
        XCTAssertEqual(report.slices.first?.installName, "@rpath/libTest.dylib")
        XCTAssertEqual(report.slices.first?.minimumOS, "16.0")
    }

    func testVerifyRejectsAnExecutable() throws {
        let data = thinDylib(fileType: 2)  // MH_EXECUTE
        XCTAssertThrowsError(try MachOParser.verifyIOSDylib(data)) { error in
            XCTAssertEqual(error as? MachOParserError, .notDylib)
        }
    }

    func testVerifyRejectsAX86Slice() throws {
        let data = thinDylib(cpuType: 0x0100_0007)  // CPU_TYPE_X86_64
        XCTAssertThrowsError(try MachOParser.verifyIOSDylib(data)) { error in
            XCTAssertEqual(error as? MachOParserError, .wrongArchitecture)
        }
    }

    func testRejectsAnELFFile() throws {
        // ELF magic 0x7F 'E' 'L' 'F'
        let data = Data([0x7F, 0x45, 0x4C, 0x46, 2, 1, 1, 0])
        XCTAssertThrowsError(try MachOParser.parse(data)) { error in
            XCTAssertEqual(error as? MachOParserError, .badMagic)
        }
    }

    func testRejectsATruncatedHeader() throws {
        let data = Data([0xCF, 0xFA, 0xED, 0xFE])
        XCTAssertThrowsError(try MachOParser.parse(data)) { error in
            XCTAssertEqual(error as? MachOParserError, .tooSmall)
        }
    }

    func testParsesAFatBinary() throws {
        let sliceA = thinDylib(installName: "@rpath/libOne.dylib")
        let sliceB = thinDylib(installName: "@rpath/libTwo.dylib", dependencies: [])
        // fat_header (big-endian) + two fat_arch entries (20 bytes each).
        var fat = Data()
        func be32(_ value: UInt32) {
            fat.append(UInt8((value >> 24) & 0xFF))
            fat.append(UInt8((value >> 16) & 0xFF))
            fat.append(UInt8((value >> 8) & 0xFF))
            fat.append(UInt8(value & 0xFF))
        }
        be32(0xCAFEBABE)
        be32(2)  // nfat_arch
        let align = 8
        let headerSize = 8 + 2 * 20
        let offsetA = headerSize
        let offsetB = offsetA + sliceA.count
        be32(0x0100_000C)  // cputype A
        be32(0)  // cpusubtype
        be32(UInt32(offsetA))
        be32(UInt32(sliceA.count))
        be32(UInt32(align))
        be32(0x0100_000C)  // cputype B
        be32(0)
        be32(UInt32(offsetB))
        be32(UInt32(sliceB.count))
        be32(UInt32(align))
        fat.append(sliceA)
        fat.append(sliceB)

        let report = try MachOParser.parse(fat)
        XCTAssertTrue(report.isUniversal)
        XCTAssertEqual(report.slices.count, 2)
        XCTAssertEqual(report.slices[0].installName, "@rpath/libOne.dylib")
        XCTAssertEqual(report.slices[1].installName, "@rpath/libTwo.dylib")
    }

    func testVersionPacking() {
        XCTAssertEqual(MachOParser.versionText(0x0010_0000), "16.0")
        XCTAssertEqual(MachOParser.versionText(0x001A_0201), "26.2.1")
    }
}
