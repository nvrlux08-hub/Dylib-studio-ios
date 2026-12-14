import Foundation
import XCTest

@testable import DylibStudioCore

final class ZipTests: XCTestCase {

    func testReadsAStoredZip() throws {
        let data = try XCTUnwrap(Data(base64Encoded: GeneratedFixtures.storedZipBase64))
        let archive = try ZipArchive(data: data)
        XCTAssertEqual(archive.entries.count, 2)
        let files = try archive.readAllFiles()
        XCTAssertEqual(String(data: try XCTUnwrap(files["a.txt"]), encoding: .utf8), "alpha contents\n")
        XCTAssertEqual(String(data: try XCTUnwrap(files["dir/b.txt"]), encoding: .utf8), "beta contents\n")
    }

    func testInflatesEveryDeflateVector() throws {
        for (name, compressed, plain) in GeneratedFixtures.deflateVectors {
            let stream = try XCTUnwrap(Data(base64Encoded: compressed), name)
            let expected = try XCTUnwrap(Data(base64Encoded: plain), name)
            let result = try Inflate.inflate(stream)
            XCTAssertEqual(result, expected, name)
        }
    }

    func testReadsTheArtifactZip() throws {
        let data = try XCTUnwrap(Data(base64Encoded: GeneratedFixtures.artifactZipBase64))
        let archive = try ZipArchive(data: data)
        let names = Set(archive.entries.map { $0.name })
        XCTAssertEqual(names, ["libTest.dylib", "metadata.json", "build.log"])
        let files = try archive.readAllFiles()
        let dylib = try XCTUnwrap(files["libTest.dylib"])
        let expectedDylib = try XCTUnwrap(Data(base64Encoded: GeneratedFixtures.fixtureDylibBase64))
        XCTAssertEqual(dylib, expectedDylib)

        // The metadata inside must decode to the runner's report.
        let metadata = try XCTUnwrap(files["metadata.json"])
        let report = try JSONDecoder().decode(BuildReport.self, from: metadata)
        XCTAssertTrue(report.success)
        XCTAssertEqual(report.outputName, "libTest.dylib")
        XCTAssertEqual(report.sdkVersion, "26.2")
    }

    func testRejectsACorruptCRC() throws {
        let data = try XCTUnwrap(Data(base64Encoded: GeneratedFixtures.storedZipBase64))
        let archive = try ZipArchive(data: data)
        var mutated = archive
        // Flip a byte inside the stored payload of a.txt.
        var bytes = [UInt8](data)
        let entry = try XCTUnwrap(archive.entries.first { $0.name == "a.txt" })
        let start = entry.localHeaderOffset + 30 + entry.name.count
        bytes[start] ^= 0xFF
        mutated = try ZipArchive(data: Data(bytes))
        let changed = try XCTUnwrap(mutated.entries.first { $0.name == "a.txt" })
        XCTAssertThrowsError(try mutated.read(changed))
    }

    func testRejectsAnEntryThatLiesAboutItsSize() throws {
        let data = try XCTUnwrap(Data(base64Encoded: GeneratedFixtures.storedZipBase64))
        var bytes = [UInt8](data)
        // The central directory entry for a.txt: find its record and rewrite
        // the uncompressed size field to something huge.
        let archive = try ZipArchive(data: data)
        // Locate the central record by scanning for the signature.
        var record = -1
        var index = 0
        while index + 4 <= bytes.count {
            if bytes[index] == 0x50, bytes[index + 1] == 0x4B, bytes[index + 2] == 0x01, bytes[index + 3] == 0x02 {
                record = index
                break
            }
            index += 1
        }
        XCTAssertGreaterThan(record, -1)
        // uncompressed size at record + 24, little-endian.
        bytes[record + 24] = 0xFF
        bytes[record + 25] = 0xFF
        bytes[record + 26] = 0x0F
        bytes[record + 27] = 0x00  // ~1 MiB
        let lying = try ZipArchive(data: Data(bytes))
        let lyingEntry = try XCTUnwrap(lying.entries.first { $0.name == "a.txt" })
        XCTAssertEqual(lyingEntry.uncompressedSize, 0x000F_FFFF)
        XCTAssertThrowsError(try lying.read(lyingEntry))
    }

    func testLimitsEntryCount() throws {
        let data = try XCTUnwrap(Data(base64Encoded: GeneratedFixtures.storedZipBase64))
        XCTAssertThrowsError(
            try ZipArchive(data: data, limits: .init(maxEntries: 1, maxNameBytes: 512, maxTotalUncompressedBytes: 1 << 20))
        ) { error in
            XCTAssertEqual(error as? ZipArchive.ZipError, .tooManyEntries)
        }
    }

    func testRejectsAnEmptyBuffer() {
        XCTAssertThrowsError(try ZipArchive(data: Data())) { error in
            XCTAssertEqual(error as? ZipArchive.ZipError, .notAZip)
        }
    }

    func testCRC32KnownVector() {
        // "123456789" → 0xCBF43926 is the canonical CRC-32 check value.
        XCTAssertEqual(CRC32.checksum(Data("123456789".utf8)), 0xCBF4_3926)
    }
}
