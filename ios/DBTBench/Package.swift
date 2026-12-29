// swift-tools-version: 6.0
import PackageDescription

let package = Package(
    name: "DBTBench",
    platforms: [.iOS(.v17), .macOS(.v14)],
    products: [
        .library(name: "DBTBench", targets: ["DBTBench"])
    ],
    targets: [
        .target(
            name: "CBench",
            cSettings: [
                // Scalar code on both sides (guest blobs are built the
                // same way) so DBT/native isolates translation overhead,
                // not NEON vectorization differences.
                .unsafeFlags(["-O2", "-fno-vectorize", "-fno-slp-vectorize", "-ffp-contract=off"])
            ]
        ),
        .target(
            name: "DBTBench",
            dependencies: ["CBench"],
            linkerSettings: [
                // Link SDK 27.1, minos 17.0 (else iOS 26/27 design-
                // compatibility mode). See ipa-builder/README.md.
                .unsafeFlags(["-Xlinker", "-platform_version", "-Xlinker", "ios",
                              "-Xlinker", "17.0", "-Xlinker", "27.1"])
            ]
        ),
    ],
    swiftLanguageModes: [.v5]
)
