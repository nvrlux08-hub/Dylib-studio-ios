import UIKit
import DylibStudioCore

/// Native syntax highlighting: a tokenizer per language family producing
/// attribute runs over the text storage. Comments, strings, numbers,
/// preprocessor lines, keywords and common types.
struct SyntaxHighlighter {
    let language: SourceLanguage

    private static let palette = Palette()

    struct Palette {
        let keyword = UIColor(red: 0.78, green: 0.42, blue: 0.94, alpha: 1)
        let type = UIColor(red: 0.42, green: 0.76, blue: 0.98, alpha: 1)
        let string = UIColor(red: 0.95, green: 0.52, blue: 0.42, alpha: 1)
        let number = UIColor(red: 0.94, green: 0.76, blue: 0.36, alpha: 1)
        let comment = UIColor(red: 0.48, green: 0.56, blue: 0.48, alpha: 1)
        let preprocessor = UIColor(red: 0.62, green: 0.62, blue: 0.68, alpha: 1)
        let plain = UIColor.label
    }

    /// Applies highlighting across `text` in `storage`.
    func highlight(_ storage: NSMutableAttributedString) {
        let text = storage.string as NSString
        let full = NSRange(location: 0, length: text.length)
        storage.setAttributes(
            [
                .font: Theme.codeFont,
                .foregroundColor: Self.palette.plain,
            ], range: full)

        guard text.length > 0 else { return }

        for (pattern, color) in patterns {
            guard let regex = try? NSRegularExpression(pattern: pattern, options: []) else { continue }
            regex.enumerateMatches(in: text as String, range: full) { match, _, _ in
                guard let match else { return }
                storage.addAttribute(.foregroundColor, value: color, range: match.range)
                if color == Self.palette.comment {
                    storage.addAttribute(.font, value: Theme.codeFont, range: match.range)
                }
            }
        }
    }

    /// Ordered so later patterns win over earlier ones for overlapping text.
    private var patterns: [(String, UIColor)] {
        var list: [(String, UIColor)] = []
        switch language {
        case .c, .cpp, .objectiveC, .objectiveCpp:
            list.append(("//[^\\n]*", Self.palette.comment))
            list.append(("/\\*[\\s\\S]*?\\*/", Self.palette.comment))
            list.append(("@?\"(\\\\.|[^\"\\\\])*\"", Self.palette.string))
            list.append(("'(\\\\.|[^'\\\\])'", Self.palette.string))
            list.append(("^\\s*#[^\\n]*", Self.palette.preprocessor))
            list.append(
                ("\\b(0[xX][0-9a-fA-F]+|0[bB][01]+|\\d+\\.?\\d*([eE][+-]?\\d+)?)[uUlLfF]*\\b", Self.palette.number))
            list.append(("\\b(\(keywords.joined(separator: "|")))\\b", Self.palette.keyword))
            list.append(("\\b(\(types.joined(separator: "|")))\\b", Self.palette.type))
        case .swift:
            list.append(("//[^\\n]*", Self.palette.comment))
            list.append(("/\\*[\\s\\S]*?\\*/", Self.palette.comment))
            list.append(("\"\"\"[\\s\\S]*?\"\"\"", Self.palette.string))
            list.append(("\"(\\\\.|[^\"\\\\])*\"", Self.palette.string))
            list.append(("\\b(0[xX][0-9a-fA-F]+|\\d+\\.?\\d*)\\b", Self.palette.number))
            list.append(("\\b(\(keywords.joined(separator: "|")))\\b", Self.palette.keyword))
            list.append(("\\b(\(types.joined(separator: "|")))\\b", Self.palette.type))
        }
        return list
    }

    private var keywords: [String] {
        switch language {
        case .c:
            ["auto", "break", "case", "const", "continue", "default", "do", "else", "enum", "extern",
                "for", "goto", "if", "inline", "register", "restrict", "return", "sizeof", "static",
                "struct", "switch", "typedef", "union", "volatile", "while", "_Bool", "_Atomic"]
        case .cpp:
            ["auto", "break", "case", "catch", "class", "const", "constexpr", "continue", "default",
                "delete", "do", "else", "enum", "explicit", "export", "extern", "for", "friend", "goto",
                "if", "inline", "namespace", "new", "noexcept", "operator", "private", "protected",
                "public", "register", "requires", "return", "sizeof", "static", "struct", "switch",
                "template", "this", "throw", "try", "typedef", "typename", "union", "using", "virtual",
                "volatile", "while"]
        case .objectiveC:
            ["auto", "break", "case", "const", "continue", "default", "do", "else", "enum", "extern",
                "for", "goto", "if", "inline", "register", "restrict", "return", "sizeof", "static",
                "struct", "switch", "typedef", "union", "volatile", "while",
                "@interface", "@implementation", "@end", "@protocol", "@property", "@synthesize",
                "@dynamic", "@class", "@selector", "@encode", "@try", "@catch", "@finally", "@throw",
                "self", "super", "nil", "Nil", "YES", "NO", "in", "out", "inout", "bycopy", "byref"]
        case .objectiveCpp:
            ["auto", "break", "case", "catch", "class", "const", "constexpr", "continue", "default",
                "delete", "do", "else", "enum", "explicit", "extern", "for", "friend", "goto", "if",
                "inline", "namespace", "new", "noexcept", "operator", "private", "protected", "public",
                "return", "sizeof", "static", "struct", "switch", "template", "this", "throw", "try",
                "typedef", "typename", "union", "using", "virtual", "volatile", "while",
                "@interface", "@implementation", "@end", "@protocol", "@property", "@synthesize",
                "@selector", "@encode", "self", "super", "nil", "YES", "NO"]
        case .swift:
            ["associatedtype", "class", "deinit", "enum", "extension", "fileprivate", "func", "import",
                "init", "inout", "internal", "let", "open", "operator", "private", "precedencegroup",
                "protocol", "public", "rethrows", "static", "struct", "subscript", "typealias", "var",
                "break", "case", "catch", "continue", "default", "defer", "do", "else", "fallthrough",
                "for", "guard", "if", "in", "repeat", "return", "throw", "switch", "where", "while",
                "as", "await", "is", "nil", "self", "Self", "super", "some", "any", "true", "false"]
        }
    }

    private var types: [String] {
        switch language {
        case .c:
            ["int", "char", "short", "long", "float", "double", "unsigned", "signed", "void", "size_t",
                "uint8_t", "uint16_t", "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t", "int64_t",
                "bool", "FILE"]
        case .cpp, .objectiveCpp:
            ["int", "char", "short", "long", "float", "double", "unsigned", "signed", "void", "bool",
                "size_t", "std", "string", "vector", "unique_ptr", "shared_ptr", "uint8_t", "uint32_t",
                "uint64_t", "int32_t", "int64_t", "NSString", "NSObject"]
        case .objectiveC:
            ["int", "char", "short", "long", "float", "double", "unsigned", "signed", "void", "BOOL",
                "NSInteger", "NSUInteger", "CGFloat", "NSString", "NSArray", "NSDictionary", "NSData",
                "NSObject", "NSError", "NSNumber", "id", "instancetype"]
        case .swift:
            ["Int", "Int8", "Int16", "Int32", "Int64", "UInt", "UInt8", "UInt16", "UInt32", "UInt64",
                "Float", "Double", "Bool", "String", "Character", "Array", "Dictionary", "Set",
                "Data", "URL", "Any", "AnyObject", "Error", "Result", "Task", "UnsafePointer",
                "UnsafeMutablePointer", "CGFloat", "NSObject", "NSString", "Void"]
        }
    }

    /// Word characters for completion and navigation.
    static func wordCharacter(_ character: Character) -> Bool {
        character.isLetter || character.isNumber || character == "_"
    }
}
