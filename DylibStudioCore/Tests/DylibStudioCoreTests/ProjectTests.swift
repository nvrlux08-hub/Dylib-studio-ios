import Foundation
import XCTest

@testable import DylibStudioCore

final class ProjectTests: XCTestCase {

    func testTemplatesBuildForEveryLanguage() {
        for language in SourceLanguage.allCases {
            let project = ProjectTemplates.makeProject(name: "Demo Kit", language: language)
            XCTAssertEqual(project.name, "Demo Kit")
            XCTAssertEqual(project.settings.outputName, "libDemo_Kit.dylib")
            XCTAssertFalse(project.sourceFiles.isEmpty, language.rawValue)
            XCTAssertEqual(project.validationProblems(), [], language.rawValue)
            // The source includes its header where the language has one.
            if language != .swift {
                XCTAssertEqual(project.headerFiles.count, 1, language.rawValue)
            }
        }
    }

    func testSafeIdentifier() {
        XCTAssertEqual(ProjectTemplates.safeIdentifier("My Lib"), "My_Lib")
        XCTAssertEqual(ProjectTemplates.safeIdentifier("3things"), "_3things")
        XCTAssertEqual(ProjectTemplates.safeIdentifier("!!!"), "Dylib")
    }

    func testValidationCatchesProblems() {
        var project = ProjectTemplates.makeProject(name: "Demo", language: .c)
        XCTAssertEqual(project.validationProblems(), [])
        project.files.removeAll { $0.role == .source }
        XCTAssertTrue(project.validationProblems().contains("The project needs at least one source file."))
        project.settings.outputName = "libDemo.so"
        XCTAssertTrue(project.validationProblems().contains { $0.hasSuffix("must end in .dylib.") })
    }

    func testArchiveRoundTrip() throws {
        let project = ProjectTemplates.makeProject(name: "Round Trip", language: .cpp)
        let encoded = try ProjectArchive(project: project).encoded()
        let decoded = try ProjectArchive.decode(encoded)
        XCTAssertEqual(decoded.project.name, "Round Trip")
        XCTAssertEqual(decoded.project.language, .cpp)
        XCTAssertEqual(decoded.project.files, project.files)
    }

    func testArchiveRejectsForeignSchema() throws {
        var archive = ProjectArchive(project: ProjectTemplates.makeProject(name: "X", language: .c))
        archive.schema = 99
        let encoder = JSONEncoder()
        let data = try encoder.encode(archive)
        XCTAssertThrowsError(try ProjectArchive.decode(data))
    }
}

final class SetupStateTests: XCTestCase {

    func testWizardResumesWhereItStopped() {
        var state = SetupState()
        XCTAssertEqual(state.resumeStep, .welcome)
        state.begin(.welcome)
        state.complete(.welcome)
        XCTAssertEqual(state.resumeStep, .prepareRuntime)
        state.begin(.prepareRuntime)
        state.fail(.prepareRuntime, note: "disk full")
        XCTAssertEqual(state.status(of: .prepareRuntime), .failed)
        // A failure leaves the wizard on that step, ready to retry.
        XCTAssertEqual(state.resumeStep, .prepareRuntime)
    }

    func testCompletion() {
        var state = SetupState()
        for step in SetupStepID.allCases {
            state.begin(step)
            state.complete(step, note: "ok")
        }
        XCTAssertTrue(state.isComplete)
    }

    func testResetClearsForward() {
        var state = SetupState()
        for step in [SetupStepID.welcome, .prepareRuntime, .connectGitHub] {
            state.begin(step)
            state.complete(step)
        }
        state.begin(.provisionRunner)
        state.fail(.provisionRunner, note: "no network")
        state.reset(from: .connectGitHub)
        XCTAssertEqual(state.status(of: .prepareRuntime), .done)
        XCTAssertEqual(state.status(of: .connectGitHub), .pending)
        XCTAssertEqual(state.status(of: .provisionRunner), .pending)
        XCTAssertEqual(state.resumeStep, .connectGitHub)
    }

    func testStateCodableRoundTrip() throws {
        var state = SetupState()
        state.begin(.verifyToolchain)
        state.complete(.verifyToolchain)
        state.xcodeVersion = "Xcode 26.2"
        let data = try JSONEncoder().encode(state)
        let decoded = try JSONDecoder().decode(SetupState.self, from: data)
        XCTAssertEqual(decoded, state)
    }
}
