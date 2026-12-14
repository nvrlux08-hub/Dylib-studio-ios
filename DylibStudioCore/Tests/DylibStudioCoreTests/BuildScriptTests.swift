import Foundation
import XCTest

@testable import DylibStudioCore

final class BuildScriptTests: XCTestCase {

    func makeManifest(
        language: SourceLanguage = .c,
        buildSystem: BuildSystemKind = .direct,
        frameworks: [String] = ["Foundation", "UIKit"]
    ) -> BuildManifest {
        BuildManifest(
            buildId: "abc123def456",
            projectName: "My Lib",
            bundleIdentifier: "dev.dylibstudio.mylib",
            language: language,
            sources: ["src/My_Lib.c"],
            headers: ["src/My_Lib.h"],
            settings: BuildSettings(
                language: language,
                frameworks: frameworks,
                buildSystem: buildSystem,
                outputName: "libMy_Lib.dylib"
            ))
    }

    func testDirectScriptHasRealToolchainCallsAndStageMarkers() throws {
        let script = BuildScript.buildScript(manifest: makeManifest())
        XCTAssertTrue(script.hasPrefix("#!/bin/bash"))
        XCTAssertTrue(script.contains("xcrun --sdk \"$SDK\" --show-sdk-path"))
        XCTAssertTrue(script.contains("SDK=iphoneos"))
        XCTAssertTrue(script.contains("-miphoneos-version-min=16.0"))
        XCTAssertTrue(script.contains("-arch arm64"))
        XCTAssertTrue(script.contains("echo \"dylibstudio: stage=compile\""))
        XCTAssertTrue(script.contains("echo \"dylibstudio: stage=link\""))
        XCTAssertTrue(script.contains("-dynamiclib"))
        XCTAssertTrue(script.contains("-install_name @rpath/libMy_Lib.dylib"))
        XCTAssertTrue(script.contains("-framework Foundation"))
        XCTAssertTrue(script.contains("-framework UIKit"))
        // Compile happens before link, and the linker is real clang.
        let compileAt = try XCTUnwrap(script.range(of: "dylibstudio: stage=compile"))
        let linkAt = try XCTUnwrap(script.range(of: "dylibstudio: stage=link"))
        XCTAssertLessThan(compileAt.lowerBound, linkAt.lowerBound)
        XCTAssertTrue(script.contains("clang -c"))
        XCTAssertTrue(script.contains("clang -dynamiclib"))
    }

    func testSwiftDirectScriptCallsSwiftc() throws {
        let script = BuildScript.buildScript(manifest: makeManifest(language: .swift))
        XCTAssertTrue(script.contains("swiftc -sdk"))
        XCTAssertTrue(script.contains("-target arm64-apple-ios16.0"))
        XCTAssertTrue(script.contains("-emit-library"))
    }

    func testSimulatorTriple() throws {
        var manifest = makeManifest(language: .swift)
        manifest.settings.sdk = .iphonesimulator
        let script = BuildScript.buildScript(manifest: manifest)
        XCTAssertTrue(script.contains("arm64-apple-ios16.0-simulator"))
    }

    func testMakefileReferencesSourcesOneLevelUp() throws {
        let makefile = BuildScript.makefile(manifest: makeManifest(buildSystem: .make))
        XCTAssertTrue(makefile.contains("SRCS := ../src/My_Lib.c"))
        XCTAssertTrue(makefile.contains("TARGET := $(OUT)/libMy_Lib.dylib"))
        XCTAssertTrue(makefile.contains("clang"))
    }

    func testCMakeListsCrossCompilesForIOS() throws {
        let cmake = BuildScript.cmakeLists(manifest: makeManifest(buildSystem: .cmake))
        XCTAssertTrue(cmake.contains("cmake_minimum_required(VERSION 3.27)"))
        XCTAssertTrue(cmake.contains("add_library(My_Lib SHARED ../src/My_Lib.c)"))
        XCTAssertTrue(cmake.contains("find_library(FRAMEWORK_FOUNDATION Foundation REQUIRED)"))
        XCTAssertTrue(cmake.contains("OUTPUT_NAME \"libMy_Lib\""))
    }

    func testCMakeWithSwiftIsRefused() {
        XCTAssertThrowsError(try BuildScript.payloadFiles(manifest: makeManifest(language: .swift, buildSystem: .cmake))) { error in
            XCTAssertEqual(error as? BuildScript.BuildScriptError, .unsupportedCombination)
        }
    }

    func testPayloadContainsEverything() throws {
        let files = try BuildScript.payloadFiles(manifest: makeManifest())
        XCTAssertNotNil(files["dylibstudio/build.sh"])
        XCTAssertNotNil(files["dylibstudio/manifest.json"])
        XCTAssertNil(files["dylibstudio/Makefile"])
        let manifestData = try XCTUnwrap(files["dylibstudio/manifest.json"].flatMap { $0.data(using: .utf8) })
        let decoded = try JSONDecoder().decode(BuildManifest.self, from: manifestData)
        XCTAssertEqual(decoded.buildId, "abc123def456")
        XCTAssertEqual(decoded.schema, BuildManifest.currentSchema)
    }

    func testReportPythonMentionsTheReportFile() {
        XCTAssertTrue(BuildScript.reportPython.contains("metadata.json"))
        XCTAssertTrue(BuildScript.reportPython.contains("otool"))
        XCTAssertTrue(BuildScript.reportPython.contains("codesign"))
    }
}

final class WorkflowTemplateTests: XCTestCase {

    func testGeneratedWorkflowIsValid() {
        let yaml = WorkflowTemplate.workflowYAML(.init(runner: "macos-26", xcode: "Xcode_26.2.app"))
        XCTAssertEqual(WorkflowTemplate.validate(yaml), [])
        XCTAssertTrue(yaml.contains("runs-on: macos-26"))
        XCTAssertTrue(yaml.contains("DEVELOPER_DIR: /Applications/Xcode_26.2.app/Contents/Developer"))
        XCTAssertTrue(yaml.contains("workflow_dispatch:"))
        XCTAssertTrue(yaml.contains("bash dylibstudio/build.sh"))
        XCTAssertTrue(yaml.contains("actions/upload-artifact@v4"))
    }

    func testBranchAndArtifactNames() {
        XCTAssertEqual(WorkflowTemplate.buildBranch("abc"), "dylibstudio/abc")
        XCTAssertEqual(WorkflowTemplate.artifactName("abc"), "dylibstudio-abc")
    }
}
