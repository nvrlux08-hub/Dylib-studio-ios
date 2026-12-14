import SwiftUI

/// Signing in to GitHub with a personal access token. The token is validated
/// against the API, then stored in the Keychain; it is never displayed again.
struct GitHubConnectView: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss

    @State private var token = ""
    @State private var isWorking = false
    @State private var errorText: String?
    @State private var connectedLogin: String?

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    SecureField("Personal access token", text: $token)
                        .autocorrectionDisabled()
                        .textInputAutocapitalization(.never)
                } header: {
                    Text("Token")
                } footer: {
                    Text(
                        "Use a fine-grained token scoped to the build repository with Contents: read and write and Actions: read and write. The token is saved in the iOS Keychain and sent only to api.github.com."
                    )
                }

                if let errorText {
                    Section {
                        Label(errorText, systemImage: "exclamationmark.triangle.fill")
                            .foregroundStyle(.orange)
                            .font(.footnote)
                    }
                }

                if let connectedLogin {
                    Section {
                        Label("Connected as \(connectedLogin)", systemImage: "checkmark.circle.fill")
                            .foregroundStyle(.green)
                    }
                }

                Section {
                    Link(
                        "Create a token on GitHub",
                        destination: URL(string: "https://github.com/settings/personal-access-tokens/new")!
                    )
                }
            }
            .navigationTitle("Connect GitHub")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    if isWorking {
                        ProgressView()
                    } else {
                        Button("Connect") {
                            Task { await connect() }
                        }
                        .fontWeight(.semibold)
                        .disabled(token.trimmingCharacters(in: .whitespaces).isEmpty)
                    }
                }
            }
        }
    }

    private func connect() async {
        isWorking = true
        errorText = nil
        do {
            let user = try await model.signIn(
                token: token.trimmingCharacters(in: .whitespacesAndNewlines))
            connectedLogin = user.login
            token = ""
            try? await Task.sleep(for: .seconds(0.8))
            dismiss()
        } catch let error as GitHubError {
            errorText = error.message
        } catch {
            errorText = error.localizedDescription
        }
        isWorking = false
    }
}
