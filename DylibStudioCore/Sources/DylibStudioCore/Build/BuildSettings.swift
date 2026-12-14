import Foundation

/// Which iOS SDK the build compiles against. The device SDK is the point of the
/// app (a real arm64 iOS dylib); the simulator SDK exists for completeness.
public enum SDKKind: String, Codable, Sendable, CaseIterable, Identifiable {
    case iphoneos
    case iphonesimulator

    public var id: String { rawValue }
    public var displayName: String { rawValue }
    /// The value `xcrun --sdk …` and `clang -isysroot` understand.
    public var xcrunName: String { rawValue }
    /// Platform triple component for the Swift compiler.
    public var tripleOS: String {
        switch self {
        case .iphoneos: "ios"
        case .iphonesimulator: "ios-simulator"
        }
    }
}

public enum Architecture: String, Codable, Sendable, CaseIterable, Identifiable {
    case arm64

    public var id: String { rawValue }
    public var displayName: String { rawValue }
    /// Mach-O CPU type this architecture expects (CPU_TYPE_ARM64).
    public var machOCPUType: UInt32 { 0x0100_000C }
}

public enum BuildConfigurationKind: String, Codable, Sendable, CaseIterable, Identifiable {
    case debug
    case release

    public var id: String { rawValue }
    public var displayName: String { rawValue == "debug" ? "Debug" : "Release" }

    public var optimizationFlags: [String] {
        switch self {
        case .debug: ["-O0", "-g"]
        case .release: ["-O2", "-DNDEBUG"]
        }
    }
}

/// How the runner turns sources into the dylib. "direct" is one compiler
/// invocation, "make" runs a generated Makefile, "cmake" runs a generated
/// CMake project with CMAKE_SYSTEM_NAME=iOS.
public enum BuildSystemKind: String, Codable, Sendable, CaseIterable, Identifiable {
    case direct
    case make
    case cmake

    public var id: String { rawValue }
    public var displayName: String {
        switch self {
        case .direct: "Direct (clang)"
        case .make: "Makefile"
        case .cmake: "CMake"
        }
    }
}

/// Everything the build script needs to know to compile and link one dylib.
public struct BuildSettings: Codable, Equatable, Sendable {
    public var sdk: SDKKind
    /// e.g. "16.0" — becomes `-miphoneos-version-min` / the Swift target.
    public var deploymentTarget: String
    public var architecture: Architecture
    public var configuration: BuildConfigurationKind
    public var language: SourceLanguage
    /// Extra flags passed to the compiler driver, one per entry.
    public var cFlags: [String]
    /// Extra flags passed at link time, one per entry.
    public var ldFlags: [String]
    /// Framework names without extension: "Foundation", "UIKit", …
    public var frameworks: [String]
    public var buildSystem: BuildSystemKind
    /// Final file name, always ending in `.dylib`.
    public var outputName: String
    /// LC_ID_DYLIB install name; nil means a sensible default.
    public var installName: String?

    public init(
        sdk: SDKKind = .iphoneos,
        deploymentTarget: String = "16.0",
        architecture: Architecture = .arm64,
        configuration: BuildConfigurationKind = .release,
        language: SourceLanguage = .c,
        cFlags: [String] = [],
        ldFlags: [String] = [],
        frameworks: [String] = ["Foundation"],
        buildSystem: BuildSystemKind = .direct,
        outputName: String? = nil,
        installName: String? = nil
    ) {
        self.sdk = sdk
        self.deploymentTarget = deploymentTarget
        self.architecture = architecture
        self.configuration = configuration
        self.language = language
        self.cFlags = cFlags
        self.ldFlags = ldFlags
        self.frameworks = frameworks
        self.buildSystem = buildSystem
        self.outputName = outputName ?? "libDylib.dylib"
        self.installName = installName
    }
}
