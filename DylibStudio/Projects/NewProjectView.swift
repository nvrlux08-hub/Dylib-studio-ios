import SwiftUI
import DylibStudioCore

/// Create a project: name, language template, first look at the output name.
struct NewProjectView: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss

    @State private var name = ""
    @State private var language: SourceLanguage = .c

    private var preview: Project {
        ProjectTemplates.makeProject(name: name.isEmpty ? "MyLibrary" : name, language: language)
    }

    var body: some View {
        NavigationStack {
            Form {
                Section("Project") {
                    TextField("Name", text: $name)
                        .autocorrectionDisabled()
                    Picker("Language", selection: $language) {
                        ForEach(SourceLanguage.allCases) { language in
                            Text(language.displayName).tag(language)
                        }
                    }
                }

                Section("Template") {
                    ForEach(preview.files) { file in
                        Label(file.name, systemImage: file.role == .source ? "doc.text" : "doc.text.fill")
                            .font(.footnote)
                    }
                    LabeledContent("Output", value: preview.settings.outputName)
                }

                Section {
                    Text(
                        "The template compiles as it stands: it exports a small, real C ABI that a test build links and verifies."
                    )
                    .font(.caption)
                    .foregroundStyle(.secondary)
                }
            }
            .navigationTitle("New Project")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Create") {
                        let project = model.createProject(name: trimmedName, language: language)
                        model.openProject = project
                        dismiss()
                    }
                    .fontWeight(.semibold)
                    .disabled(trimmedName.isEmpty)
                }
            }
        }
    }

    private var trimmedName: String {
        name.trimmingCharacters(in: .whitespacesAndNewlines)
    }
}
