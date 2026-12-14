import Foundation

/// The steps of the first-launch wizard. Each step does real work; the state
/// persists after every transition so the wizard resumes where it stopped,
/// retries after failures, and can be re-run later from Settings.
public enum SetupStepID: String, Codable, Sendable, CaseIterable, Identifiable {
    case welcome
    case prepareRuntime
    case connectGitHub
    case provisionRunner
    case verifyToolchain
    case testBuild
    case finished

    public var id: String { rawValue }

    public var title: String {
        switch self {
        case .welcome: "Welcome"
        case .prepareRuntime: "Prepare the build runtime"
        case .connectGitHub: "Connect GitHub Actions"
        case .provisionRunner: "Configure the macOS build service"
        case .verifyToolchain: "Check Xcode and the iOS SDK"
        case .testBuild: "Build a test dylib"
        case .finished: "All set"
        }
    }

    public var detail: String {
        switch self {
        case .welcome:
            "Dylib Studio compiles real iOS dynamic libraries on a macOS build service and delivers them to this device."
        case .prepareRuntime:
            "Creating the workspace, project templates and the on-device Mach-O verifier."
        case .connectGitHub:
            "Signing in to GitHub and storing the token in the Keychain."
        case .provisionRunner:
            "Creating the private build repository and the build workflow automatically."
        case .verifyToolchain:
            "Asking the runner which Xcode and iOS SDK versions it has, and proving the compiler and linker work."
        case .testBuild:
            "Compiling, linking and verifying a small test dylib end to end."
        case .finished:
            "Everything is ready. Projects build with the Build Dylib button."
        }
    }

    public var systemImage: String {
        switch self {
        case .welcome: "hammer.fill"
        case .prepareRuntime: "shippingbox.fill"
        case .connectGitHub: "person.crop.circle.badge.checkmark"
        case .provisionRunner: "server.rack"
        case .verifyToolchain: "wrench.and.screwdriver.fill"
        case .testBuild: "bolt.fill"
        case .finished: "checkmark.seal.fill"
        }
    }
}

public enum SetupStepStatus: String, Codable, Sendable {
    case pending
    case running
    case done
    case failed
}

public struct SetupStepState: Codable, Equatable, Sendable {
    public var status: SetupStepStatus
    public var note: String

    public init(status: SetupStepStatus = .pending, note: String = "") {
        self.status = status
        self.note = note
    }
}

/// Persisted wizard state. Codable so it survives relaunches; every mutation
/// goes through the small transition API so the record stays consistent.
public struct SetupState: Codable, Equatable, Sendable {
    public static let currentSchema = 1

    public var schema: Int
    public var steps: [String: SetupStepState]
    public var currentStep: SetupStepID
    public var updatedAt: Date
    /// Toolchain facts the probe discovered, shown on the dashboard.
    public var xcodeVersion: String?
    public var sdkVersions: [String]
    public var compilerVersion: String?

    public init(
        schema: Int = SetupState.currentSchema,
        steps: [String: SetupStepState] = [:],
        currentStep: SetupStepID = .welcome,
        updatedAt: Date = Date(),
        xcodeVersion: String? = nil,
        sdkVersions: [String] = [],
        compilerVersion: String? = nil
    ) {
        self.schema = schema
        self.steps = steps
        self.currentStep = currentStep
        self.updatedAt = updatedAt
        self.xcodeVersion = xcodeVersion
        self.sdkVersions = sdkVersions
        self.compilerVersion = compilerVersion
    }

    public func status(of step: SetupStepID) -> SetupStepStatus {
        steps[step.rawValue]?.status ?? .pending
    }

    public var isComplete: Bool {
        SetupStepID.allCases.allSatisfy { status(of: $0) == .done }
    }

    /// The step to show: the first unfinished one, or where the user left off.
    public var resumeStep: SetupStepID {
        for step in SetupStepID.allCases where status(of: step) != .done {
            return step
        }
        return .finished
    }

    public mutating func begin(_ step: SetupStepID) {
        currentStep = step
        steps[step.rawValue] = SetupStepState(status: .running, note: steps[step.rawValue]?.note ?? "")
        updatedAt = Date()
    }

    public mutating func complete(_ step: SetupStepID, note: String = "") {
        steps[step.rawValue] = SetupStepState(status: .done, note: note)
        updatedAt = Date()
    }

    public mutating func fail(_ step: SetupStepID, note: String) {
        steps[step.rawValue] = SetupStepState(status: .failed, note: note)
        updatedAt = Date()
    }

    /// Clears a failure (and everything after it) so the wizard can run again.
    public mutating func reset(from step: SetupStepID) {
        var clearing = false
        for candidate in SetupStepID.allCases {
            if candidate == step { clearing = true }
            if clearing {
                steps[candidate.rawValue] = SetupStepState(status: .pending, note: "")
            }
        }
        currentStep = step
        updatedAt = Date()
    }
}
