import SwiftUI
import DylibStudioCore

/// Everything that shapes a build: SDK, deployment target, architecture,
/// configuration, language, compiler and linker flags, frameworks, and the
/// build system (Direct / Makefile / CMake).
struct BuildConfigurationView: View {
    @Environment(AppModel.self) private var model
    let projectID: UUID

    @State private var cFlag = ""
    @State private var ldFlag = ""
    @State private var framework = ""

    private var project: Project? { model.projects.first { $0.id == projectID } }

    var body: some View {
        Group {
            if let project {
                form(project)
            } else {
                ContentUnavailableView("Project Not Found", systemImage: "questionmark.folder")
            }
        }
        .navigationTitle("Build Configuration")
        .navigationBarTitleDisplayMode(.inline)
    }

    private func form(_ project: Project) -> some View {
        Form {
            Section("Toolchain") {
                Picker("iOS SDK", selection: binding(project, \.sdk)) {
                    ForEach(SDKKind.allCases) { sdk in
                        Text(sdk.displayName).tag(sdk)
                    }
                }
                HStack {
                    Text("Deployment target")
                    Spacer()
                    TextField("16.0", text: binding(project, \.deploymentTarget))
                        .multilineTextAlignment(.trailing)
                        .keyboardType(.decimalPad)
                        .frame(width: 80)
                }
                LabeledContent("Architecture", value: project.settings.architecture.displayName)
                Picker("Configuration", selection: binding(project, \.configuration)) {
                    ForEach(BuildConfigurationKind.allCases) { configuration in
                        Text(configuration.displayName).tag(configuration)
                    }
                }
                LabeledContent("Language", value: project.language.displayName)
            }

            Section("Build System") {
                Picker("Build system", selection: binding(project, \.buildSystem)) {
                    ForEach(BuildSystemKind.allCases) { system in
                        Text(system.displayName).tag(system)
                    }
                }
                if project.settings.buildSystem == .cmake && project.language == .swift {
                    Text("Swift projects build with Direct or Makefile; CMake cannot cross-compile Swift for iOS here.")
                        .font(.caption)
                        .foregroundStyle(.orange)
                }
            }

            Section("Output") {
                HStack {
                    Text("File name")
                    Spacer()
                    TextField("libName.dylib", text: binding(project, \.outputName))
                        .multilineTextAlignment(.trailing)
                        .autocorrectionDisabled()
                        .textInputAutocapitalization(.never)
                }
                HStack {
                    Text("Install name")
                    Spacer()
                    TextField(
                        "@rpath/\(project.settings.outputName)",
                        text: installNameBinding(project)
                    )
                    .multilineTextAlignment(.trailing)
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                }
            }

            Section("Frameworks") {
                ForEach(project.settings.frameworks, id: \.self) { name in
                    HStack {
                        Image(systemName: "app.badge.checkmark")
                            .foregroundStyle(Theme.accent)
                        Text(name)
                        Spacer()
                        Button {
                            mutate(project) { $0.settings.frameworks.removeAll { $0 == name } }
                        } label: {
                            Image(systemName: "minus.circle.fill").foregroundStyle(.red)
                        }
                        .buttonStyle(.plain)
                    }
                }
                HStack {
                    TextField("Foundation", text: $framework)
                        .autocorrectionDisabled()
                        .textInputAutocapitalization(.never)
                    Button("Add") {
                        let trimmed = framework.trimmingCharacters(in: .whitespaces)
                        guard !trimmed.isEmpty else { return }
                        mutate(project) { $0.settings.frameworks.append(trimmed) }
                        framework = ""
                    }
                    .disabled(framework.trimmingCharacters(in: .whitespaces).isEmpty)
                }
            }

            Section("Compiler Flags") {
                ForEach(project.settings.cFlags, id: \.self) { flag in
                    HStack {
                        Text(flag).font(.footnote.monospaced())
                        Spacer()
                        Button {
                            mutate(project) { $0.settings.cFlags.removeAll { $0 == flag } }
                        } label: {
                            Image(systemName: "minus.circle.fill").foregroundStyle(.red)
                        }
                        .buttonStyle(.plain)
                    }
                }
                HStack {
                    TextField("-fvisibility=hidden", text: $cFlag)
                        .autocorrectionDisabled()
                        .textInputAutocapitalization(.never)
                        .font(.footnote.monospaced())
                    Button("Add") {
                        let trimmed = cFlag.trimmingCharacters(in: .whitespaces)
                        guard !trimmed.isEmpty else { return }
                        mutate(project) { $0.settings.cFlags.append(trimmed) }
                        cFlag = ""
                    }
                    .disabled(cFlag.trimmingCharacters(in: .whitespaces).isEmpty)
                }
            }

            Section("Linker Flags") {
                ForEach(project.settings.ldFlags, id: \.self) { flag in
                    HStack {
                        Text(flag).font(.footnote.monospaced())
                        Spacer()
                        Button {
                            mutate(project) { $0.settings.ldFlags.removeAll { $0 == flag } }
                        } label: {
                            Image(systemName: "minus.circle.fill").foregroundStyle(.red)
                        }
                        .buttonStyle(.plain)
                    }
                }
                HStack {
                    TextField("-Wl,-dead_strip", text: $ldFlag)
                        .autocorrectionDisabled()
                        .textInputAutocapitalization(.never)
                        .font(.footnote.monospaced())
                    Button("Add") {
                        let trimmed = ldFlag.trimmingCharacters(in: .whitespaces)
                        guard !trimmed.isEmpty else { return }
                        mutate(project) { $0.settings.ldFlags.append(trimmed) }
                        ldFlag = ""
                    }
                    .disabled(ldFlag.trimmingCharacters(in: .whitespaces).isEmpty)
                }
            }

            Section {
                Text(
                    "Builds run on the macOS runner with the Apple SDK selected above. The output is verified here as a genuine arm64 Mach-O dylib before it is saved."
                )
                .font(.caption)
                .foregroundStyle(.secondary)
            }
        }
    }

    private func mutate(_ project: Project, _ change: (inout Project) -> Void) {
        var updated = project
        change(&updated)
        updated.updatedAt = Date()
        model.save(updated)
    }

    private func binding<T>(_ project: Project, _ keyPath: WritableKeyPath<BuildSettings, T>) -> Binding<T> {
        Binding(
            get: { project.settings[keyPath: keyPath] },
            set: { newValue in
                mutate(project) { $0.settings[keyPath: keyPath] = newValue }
            })
    }

    private func installNameBinding(_ project: Project) -> Binding<String> {
        Binding(
            get: { project.settings.installName ?? "" },
            set: { newValue in
                mutate(project) {
                    $0.settings.installName = newValue.isEmpty ? nil : newValue
                }
            })
    }
}
