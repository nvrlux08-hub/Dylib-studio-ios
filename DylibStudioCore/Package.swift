// swift-tools-version: 6.0
import PackageDescription

// DylibStudioCore: everything about a dylib project that is not UI — the
// project model and its templates, the build manifest and the build script the
// macOS runner executes, the GitHub Actions integration (workflow template,
// REST client, ZIP retrieval), Mach-O inspection, and the resumable setup
// state. No UIKit, no SwiftUI: `swift test` runs it on macOS or Linux, and the
// iOS application imports it.
let package = Package(
    name: "DylibStudioCore",
    platforms: [.macOS("27.0"), .iOS("26.0")],
    products: [
        .library(name: "DylibStudioCore", targets: ["DylibStudioCore"]),
    ],
    targets: [
        .target(name: "DylibStudioCore"),
        .testTarget(name: "DylibStudioCoreTests", dependencies: ["DylibStudioCore"]),
    ]
)
