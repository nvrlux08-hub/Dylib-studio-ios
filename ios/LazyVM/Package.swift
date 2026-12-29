// swift-tools-version: 6.0
import PackageDescription

let package = Package(
    name: "LazyVM",
    platforms: [.iOS(.v17), .macOS(.v14)],
    products: [
        .library(name: "LazyVM", targets: ["LazyVM"])
    ],
    targets: [
        .target(
            name: "CVM",
            cSettings: [
                // Host code (DBT core + machine model): plain -O2.
                // Unlike DBTBench there is no native-vs-DBT fairness
                // reason to disable vectorization here.
                .unsafeFlags(["-O2"])
            ],
            linkerSettings: [
                .linkedLibrary("z") // gzip Image inflate in vm_runner.c
            ]
        ),
        .target(
            name: "LazyVM",
            dependencies: ["CVM"],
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
