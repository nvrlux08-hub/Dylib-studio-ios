import Foundation

/// Fills a new project with the files of its template: one source file, one
/// public header where the language has headers, and settings that build as
/// they stand. The code compiles to a dylib that exports one real symbol per
/// language convention, so a test build has something meaningful to link.
public enum ProjectTemplates {
    public static func makeProject(name: String, language: SourceLanguage) -> Project {
        let safeName = Self.safeIdentifier(name)
        let outputName = "lib\(safeName).dylib"
        let files = templateFiles(name: name, safeName: safeName, language: language)
        let settings = BuildSettings(language: language, outputName: outputName)
        return Project(
            name: name,
            bundleIdentifier: "dev.dylibstudio.\(safeName.lowercased())",
            summary: "",
            language: language,
            files: files,
            settings: settings
        )
    }

    /// A name usable in a file name, a symbol and a C identifier.
    public static func safeIdentifier(_ name: String) -> String {
        var out = ""
        for scalar in name.unicodeScalars {
            if CharacterSet.alphanumerics.contains(scalar) || scalar == "_" {
                out.unicodeScalars.append(scalar)
            } else if scalar == " " || scalar == "-" {
                out += "_"
            }
        }
        if out.isEmpty { out = "Dylib" }
        if let first = out.unicodeScalars.first, CharacterSet.decimalDigits.contains(first) {
            out = "_" + out
        }
        return out
    }

    static func templateFiles(name: String, safeName: String, language: SourceLanguage) -> [ProjectFile] {
        switch language {
        case .c:
            return [
                ProjectFile(
                    name: "\(safeName).c", role: .source,
                    contents: """
                    #include "\(safeName).h"
                    #include <string.h>

                    int \(safeName)_add(int a, int b) {
                        return a + b;
                    }

                    const char *\(safeName)_version(void) {
                        return "1.0.0";
                    }
                    """),
                ProjectFile(
                    name: "\(safeName).h", role: .header,
                    contents: """
                    #ifndef \(safeName.uppercased())_H
                    #define \(safeName.uppercased())_H

                    #ifdef __cplusplus
                    extern "C" {
                    #endif

                    int \(safeName)_add(int a, int b);
                    const char *\(safeName)_version(void);

                    #ifdef __cplusplus
                    }
                    #endif

                    #endif
                    """),
            ]
        case .cpp:
            return [
                ProjectFile(
                    name: "\(safeName).cpp", role: .source,
                    contents: """
                    #include "\(safeName).h"

                    int \(safeName)_add(int a, int b) {
                        return a + b;
                    }

                    const char *\(safeName)_version() {
                        return "1.0.0";
                    }
                    """),
                ProjectFile(
                    name: "\(safeName).h", role: .header,
                    contents: """
                    #ifndef \(safeName.uppercased())_H
                    #define \(safeName.uppercased())_H

                    int \(safeName)_add(int a, int b);
                    const char *\(safeName)_version();

                    #endif
                    """),
            ]
        case .objectiveC:
            return [
                ProjectFile(
                    name: "\(safeName).m", role: .source,
                    contents: """
                    #import <Foundation/Foundation.h>
                    #import "\(safeName).h"

                    int \(safeName)_add(int a, int b) {
                        return a + b;
                    }

                    NSString *\(safeName)_version(void) {
                        return @"1.0.0";
                    }
                    """),
                ProjectFile(
                    name: "\(safeName).h", role: .header,
                    contents: """
                    #ifndef \(safeName.uppercased())_H
                    #define \(safeName.uppercased())_H

                    #import <Foundation/Foundation.h>

                    int \(safeName)_add(int a, int b);
                    NSString *\(safeName)_version(void);

                    #endif
                    """),
            ]
        case .objectiveCpp:
            return [
                ProjectFile(
                    name: "\(safeName).mm", role: .source,
                    contents: """
                    #import <Foundation/Foundation.h>
                    #import "\(safeName).h"
                    #include <string>

                    int \(safeName)_add(int a, int b) {
                        return a + b;
                    }

                    NSString *\(safeName)_version() {
                        return [NSString stringWithFormat:@"%s", "1.0.0"];
                    }
                    """),
                ProjectFile(
                    name: "\(safeName).h", role: .header,
                    contents: """
                    #ifndef \(safeName.uppercased())_H
                    #define \(safeName.uppercased())_H

                    #import <Foundation/Foundation.h>

                    int \(safeName)_add(int a, int b);
                    NSString *\(safeName)_version();

                    #endif
                    """),
            ]
        case .swift:
            return [
                ProjectFile(
                    name: "\(safeName).swift", role: .source,
                    contents: """
                    import Foundation

                    @_cdecl("\(safeName)_add")
                    public func \(safeName)_add(_ a: Int32, _ b: Int32) -> Int32 {
                        a + b
                    }

                    @_cdecl("\(safeName)_version")
                    public func \(safeName)_version() -> UnsafePointer<CChar> {
                        // strdup once: the pointer must outlive the call.
                        let stored = strdup("1.0.0")!
                        return UnsafePointer(stored)
                    }
                    """),
            ]
        }
    }
}
