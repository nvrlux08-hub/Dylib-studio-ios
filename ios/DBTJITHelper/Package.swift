// swift-tools-version:6.0
import PackageDescription
import Foundation
let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent().path
let package = Package(
    name: "DBTJITHelperApp",
    platforms: [.iOS("26.0")],
    products: [.library(name: "DBTJITHelper", targets: ["DBTJITHelper"])],
    targets: [
        .target(
            name: "DBTJITHelper",
            swiftSettings: [
                .unsafeFlags(["-F\(root)/../Vendor/StikJIT.xcframework/ios-arm64"]),
            ],
            linkerSettings: [
                .unsafeFlags([
                    "-Xlinker", "-application_extension",
                    "-Xlinker", "-u", "-Xlinker", "_OBJC_CLASS_$_DBTJITHelperHandler",
                    "-Xlinker", "-e", "-Xlinker", "_NSExtensionMain",
                    "-Xlinker", "-platform_version", "-Xlinker", "ios",
                    "-Xlinker", "26.0", "-Xlinker", "27.1",
                    "-F\(root)/../Vendor/StikJIT.xcframework/ios-arm64",
                    "-framework", "StikJIT",
                    "-Xlinker", "-rpath", "-Xlinker", "@executable_path/../../Frameworks",
                ]),
            ]
        ),
    ],
    swiftLanguageModes: [.v5]
)
