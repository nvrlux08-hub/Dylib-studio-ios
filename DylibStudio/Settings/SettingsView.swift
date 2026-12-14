import SwiftUI
import DylibStudioCore

/// Settings: appearance, the GitHub account, the build service, defaults, and
/// a way to re-run setup whenever the environment changes.
struct SettingsView: View {
    @Environment(AppModel.self) private var model
    @State private var showsConnect = false

    var body: some View {
        NavigationStack {
            Form {
                Section("Appearance") {
                    Picker("Theme", selection: Binding(get: { model.settings.appearance }, set: {
                        model.settings.appearance = $0
                        model.persistSettings()
                    })) {
                        ForEach(AppearanceMode.allCases) { mode in
                            Text(mode.label).tag(mode)
                        }
                    }
                    .pickerStyle(.segmented)
                }

                Section("GitHub") {
                    if let account = model.account {
                        LabeledContent("Account", value: account.login)
                        Button("Sign Out", role: .destructive) {
                            model.signOut()
                        }
                    } else {
                        Button {
                            showsConnect = true
                        } label: {
                            Label("Connect GitHub", systemImage: "person.crop.circle.badge.plus")
                        }
                    }
                    NavigationLink {
                        BuildHistoryView()
                    } label: {
                        Label("Build History", systemImage: "clock.arrow.circlepath")
                    }
                }

                Section("Build Service") {
                    Picker("Runner", selection: Binding(get: { model.settings.runner }, set: {
                        model.settings.runner = $0
                        model.persistSettings()
                    })) {
                        Text("macos-15 (Xcode 26)").tag("macos-15")
                        Text("macos-26 (latest Xcode)").tag("macos-26")
                    }
                    HStack {
                        Text("Xcode")
                        Spacer()
                        TextField("Image default", text: Binding(get: { model.settings.xcode }, set: {
                            model.settings.xcode = $0
                            model.persistSettings()
                        }))
                        .multilineTextAlignment(.trailing)
                        .autocorrectionDisabled()
                        .textInputAutocapitalization(.never)
                    }
                    if !model.settings.buildRepository.isEmpty {
                        LabeledContent(
                            "Repository",
                            value: "\(model.settings.buildRepositoryOwner)/\(model.settings.buildRepository)")
                    }
                }

                Section("Defaults") {
                    Picker("Configuration", selection: Binding(get: { model.settings.defaultConfiguration }, set: {
                        model.settings.defaultConfiguration = $0
                        model.persistSettings()
                    })) {
                        ForEach(BuildConfigurationKind.allCases) { configuration in
                            Text(configuration.displayName).tag(configuration)
                        }
                    }
                    HStack {
                        Text("Deployment target")
                        Spacer()
                        TextField(
                            "16.0",
                            text: Binding(get: { model.settings.defaultDeploymentTarget }, set: {
                                model.settings.defaultDeploymentTarget = $0
                                model.persistSettings()
                            })
                        )
                        .multilineTextAlignment(.trailing)
                        .keyboardType(.decimalPad)
                        .frame(width: 80)
                    }
                }

                Section("Setup") {
                    if let xcode = model.setupState.xcodeVersion, !xcode.isEmpty {
                        LabeledContent("Xcode (runner)", value: xcode)
                    }
                    if let sdk = model.setupState.sdkVersions.first {
                        LabeledContent("iOS SDK", value: sdk)
                    }
                    Button {
                        model.showsSetup = true
                    } label: {
                        Label("Re-run Setup Wizard", systemImage: "arrow.counterclockwise.circle")
                    }
                }

                Section {
                    LabeledContent("App", value: "Dylib Studio")
                    Text("Builds real arm64 Mach-O dynamic libraries on a macOS runner with the Apple SDK, verified on device before they are kept.")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }
            .navigationTitle("Settings")
            .sheet(isPresented: $showsConnect) {
                GitHubConnectView()
            }
        }
    }
}
