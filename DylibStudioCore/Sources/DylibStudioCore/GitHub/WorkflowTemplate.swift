import Foundation

/// The workflow file Dylib Studio writes into the user's build repository the
/// first time it connects. It is generic: every build runs the same YAML and
/// executes `dylibstudio/build.sh` from the branch the app dispatched on. The
/// user never creates, reads or edits this file.
public enum WorkflowTemplate {
    public static let workflowPath = ".github/workflows/dylibstudio.yml"
    public static let workflowName = "Dylib Studio Build"
    public static let eventName = "dylibstudio"

    /// Branch prefix for build payload commits.
    public static func buildBranch(_ buildId: String) -> String {
        "dylibstudio/\(buildId)"
    }

    /// The artifact name a build uploads.
    public static func artifactName(_ buildId: String) -> String {
        "dylibstudio-\(buildId)"
    }

    public struct Parameters: Equatable, Sendable {
        /// macOS runner image label: macos-15, macos-26, …
        public var runner: String
        /// `DEVELOPER_DIR` Xcode selection, e.g. "Xcode_16.4.app". Empty lets
        /// the image default stand.
        public var xcode: String
        public var timeoutMinutes: Int

        public init(runner: String = "macos-15", xcode: String = "", timeoutMinutes: Int = 30) {
            self.runner = runner
            self.xcode = xcode
            self.timeoutMinutes = timeoutMinutes
        }
    }

    public static func workflowYAML(_ parameters: Parameters) -> String {
        var lines: [String] = []
        lines.append("# Written automatically by Dylib Studio. Do not edit.")
        lines.append("name: \(workflowName)")
        lines.append("on:")
        lines.append("  workflow_dispatch:")
        lines.append("    inputs:")
        lines.append("      build_id:")
        lines.append("        description: Build id from Dylib Studio")
        lines.append("        required: true")
        lines.append("permissions:")
        lines.append("  contents: read")
        lines.append("jobs:")
        lines.append("  build:")
        lines.append("    runs-on: \(parameters.runner)")
        lines.append("    timeout-minutes: \(parameters.timeoutMinutes)")
        if !parameters.xcode.isEmpty {
            lines.append("    env:")
            lines.append("      DEVELOPER_DIR: /Applications/\(parameters.xcode)/Contents/Developer")
        }
        lines.append("    steps:")
        lines.append("      - name: Check out the build payload")
        lines.append("        uses: actions/checkout@v4")
        lines.append("      - name: Show toolchain")
        lines.append("        run: |")
        lines.append("          xcodebuild -version")
        lines.append("          xcrun --sdk iphoneos --show-sdk-version")
        lines.append("          clang --version | head -1")
        lines.append("      - name: Build the dylib")
        lines.append("        run: bash dylibstudio/build.sh")
        lines.append("      - name: Upload the artifact")
        lines.append("        if: always()")
        lines.append("        uses: actions/upload-artifact@v4")
        lines.append("        with:")
        lines.append("          name: \(artifactName("${{ inputs.build_id }}"))")
        lines.append("          path: out/")
        lines.append("          if-no-files-found: warn")
        return lines.joined(separator: "\n") + "\n"
    }

    /// Cheap sanity checks a generated workflow must pass before it is written.
    public static func validate(_ yaml: String) -> [String] {
        var problems: [String] = []
        if !yaml.contains("workflow_dispatch:") {
            problems.append("The workflow does not trigger on workflow_dispatch.")
        }
        if !yaml.contains("dylibstudio/build.sh") {
            problems.append("The workflow does not run dylibstudio/build.sh.")
        }
        if !yaml.contains("actions/checkout@") {
            problems.append("The workflow does not check out the payload.")
        }
        if !yaml.contains("actions/upload-artifact@") {
            problems.append("The workflow does not upload an artifact.")
        }
        return problems
    }
}
