import Foundation

/// A raw DEFLATE (RFC 1951) decoder, written from the specification: stored,
/// fixed-Huffman and dynamic-Huffman blocks. Used to unpack the ZIP archives
/// the GitHub Actions artifacts API returns, without any external library.
public enum Inflate {
    public enum Error: Swift.Error, Equatable {
        case corruptData
        case invalidHuffmanCode
        case outputTooLarge
    }

    /// Inflates a raw deflate stream.
    public static func inflate(_ input: Data, maxOutput: Int = 256 * 1024 * 1024) throws -> Data {
        var reader = Reader(input)

        final class Sink {
            var bytes: [UInt8] = []
            let limit: Int
            init(limit: Int) { self.limit = limit }
        }
        let sink = Sink(limit: maxOutput)

        func emit(_ byte: UInt8) throws {
            if sink.bytes.count >= sink.limit { throw Error.outputTooLarge }
            sink.bytes.append(byte)
        }
        func copyBack(distance: Int, length: Int) throws {
            guard distance > 0, distance <= sink.bytes.count else { throw Error.corruptData }
            if sink.bytes.count + length > sink.limit { throw Error.outputTooLarge }
            var start = sink.bytes.count - distance
            for _ in 0..<length {
                let byte = sink.bytes[start]
                sink.bytes.append(byte)
                start += 1
            }
        }

        while true {
            let final = try reader.bits(1)
            let kind = try reader.bits(2)
            switch kind {
            case 0:
                // Stored: skip to byte boundary, then LEN/NLEN and raw bytes.
                reader.alignToByte()
                let lo = try reader.bits(8)
                let hi = try reader.bits(8)
                _ = try reader.bits(8)
                _ = try reader.bits(8)
                let length = lo | (hi << 8)
                for _ in 0..<length {
                    try emit(UInt8(try reader.bits(8)))
                }
            case 1:
                let lit = try Huffman.fixedLiteral()
                let dist = try Huffman.fixedDistance()
                try decodeBlock(lit: lit, dist: dist, reader: &reader, emit: emit, copy: copyBack)
            case 2:
                let (lit, dist) = try readDynamicTables(&reader)
                try decodeBlock(lit: lit, dist: dist, reader: &reader, emit: emit, copy: copyBack)
            default:
                throw Error.corruptData
            }
            if final == 1 { break }
        }
        return Data(sink.bytes)
    }

    private static func decodeBlock(
        lit: Huffman, dist: Huffman,
        reader: inout Reader,
        emit: (UInt8) throws -> Void,
        copy: (Int, Int) throws -> Void
    ) throws {
        while true {
            let symbol = try lit.decode(&reader)
            if symbol < 256 {
                try emit(UInt8(symbol))
            } else if symbol == 256 {
                return
            } else {
                let index = symbol - 257
                guard index < Tables.lengthBase.count else { throw Error.corruptData }
                let lengthExtra = try reader.bits(Tables.lengthExtra[index])
                let length = Tables.lengthBase[index] + lengthExtra
                let distSymbol = try dist.decode(&reader)
                guard distSymbol < Tables.distBase.count else { throw Error.corruptData }
                let distExtra = try reader.bits(Tables.distExtra[distSymbol])
                let distance = Tables.distBase[distSymbol] + distExtra
                try copy(distance, length)
            }
        }
    }

    private static func readDynamicTables(_ reader: inout Reader) throws -> (Huffman, Huffman) {
        let hlit = try reader.bits(5) + 257
        let hdist = try reader.bits(5) + 1
        let hclen = try reader.bits(4) + 4
        guard hlit <= 286, hdist <= 32 else { throw Error.corruptData }

        var codeLengths = [Int](repeating: 0, count: 19)
        for index in 0..<hclen {
            codeLengths[Tables.codeLengthOrder[index]] = try reader.bits(3)
        }
        let codeHuffman = try Huffman(lengths: codeLengths)

        var lengths = [Int](repeating: 0, count: hlit + hdist)
        var index = 0
        while index < lengths.count {
            let symbol = try codeHuffman.decode(&reader)
            switch symbol {
            case 0...15:
                lengths[index] = symbol
                index += 1
            case 16:
                guard index > 0 else { throw Error.corruptData }
                let previous = lengths[index - 1]
                let extra16 = try reader.bits(2)
                var remaining = 3 + extra16
                while remaining > 0, index < lengths.count {
                    lengths[index] = previous
                    index += 1
                    remaining -= 1
                }
                if remaining > 0 { throw Error.corruptData }
            case 17:
                let extra17 = try reader.bits(3)
                var remaining = 3 + extra17
                while remaining > 0, index < lengths.count {
                    lengths[index] = 0
                    index += 1
                    remaining -= 1
                }
                if remaining > 0 { throw Error.corruptData }
            case 18:
                let extra18 = try reader.bits(7)
                var remaining = 11 + extra18
                while remaining > 0, index < lengths.count {
                    lengths[index] = 0
                    index += 1
                    remaining -= 1
                }
                if remaining > 0 { throw Error.corruptData }
            default:
                throw Error.corruptData
            }
        }
        let literal = try Huffman(lengths: Array(lengths[0..<hlit]))
        let distance = try Huffman(lengths: Array(lengths[hlit..<(hlit + hdist)]))
        return (literal, distance)
    }

    // MARK: - Bit reader (LSB-first)

    struct Reader {
        let bytes: [UInt8]
        var index = 0
        var bitBuffer = 0
        var bitCount = 0

        init(_ data: Data) {
            self.bytes = [UInt8](data)
        }

        mutating func bits(_ count: Int) throws -> Int {
            while bitCount < count {
                guard index < bytes.count else { throw Error.corruptData }
                bitBuffer |= Int(bytes[index]) << bitCount
                bitCount += 8
                index += 1
            }
            let value = bitBuffer & ((1 << count) - 1)
            bitBuffer >>= count
            bitCount -= count
            return value
        }

        mutating func alignToByte() {
            bitBuffer = 0
            bitCount = 0
        }
    }

    // MARK: - Canonical Huffman

    struct Huffman {
        let counts: [Int]
        let symbols: [Int]

        init(lengths: [Int]) throws {
            var counts = [Int](repeating: 0, count: 16)
            for length in lengths {
                guard length >= 0, length <= 15 else { throw Error.corruptData }
                counts[length] += 1
            }
            counts[0] = 0
            // An empty table (no codes) is legal for a distance table that is
            // never used; decoding from it fails cleanly below.
            var offsets = [Int](repeating: 0, count: 16)
            for length in 1...15 {
                offsets[length] = offsets[length - 1] + counts[length - 1]
            }
            var symbols = [Int](repeating: 0, count: lengths.count)
            for (symbol, length) in lengths.enumerated() where length != 0 {
                symbols[offsets[length]] = symbol
                offsets[length] += 1
            }
            self.counts = counts
            self.symbols = symbols
        }

        func decode(_ reader: inout Inflate.Reader) throws -> Int {
            var code = 0
            var first = 0
            var index = 0
            for length in 1...15 {
                code |= try reader.bits(1)
                let count = counts[length]
                if code - first < count {
                    return symbols[index + (code - first)]
                }
                index += count
                first = (first + count) << 1
                code <<= 1
            }
            throw Error.invalidHuffmanCode
        }

        static func fixedLiteral() throws -> Huffman {
            var lengths = [Int](repeating: 8, count: 288)
            for index in 144..<256 { lengths[index] = 9 }
            for index in 256..<280 { lengths[index] = 7 }
            return try Huffman(lengths: lengths)
        }

        static func fixedDistance() throws -> Huffman {
            try Huffman(lengths: [Int](repeating: 5, count: 32))
        }
    }

    // MARK: - RFC 1951 tables

    enum Tables {
        static let lengthBase = [
            3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99,
            115, 131, 163, 195, 227, 258,
        ]
        static let lengthExtra = [
            0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
        ]
        static let distBase = [
            1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025,
            1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
        ]
        static let distExtra = [
            0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12,
            12, 13, 13,
        ]
        static let codeLengthOrder = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]
    }
}
