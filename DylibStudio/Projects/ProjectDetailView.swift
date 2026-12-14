import SwiftUI
import DylibStudioCore

/// One project: its files, its configuration, and the path to building it.
struct ProjectDetailView: View {
    @Environment(AppModel.self) private var model
    let projectID: UUID

    @State private var showsAddFile = false
    @State private var newFileName = ""
    @State private var newFileRole: ProjectFileRole = .source
    @State private var showsExporter = false

    private var project: Project? {
        model.projects.first { $0.id == projectID }
    }

    var body: some View {
        Group {
            if let project {
                content(project)
            } else {
                ContentUnavailableView("Project Not Found", systemImage: "questionmark.folder")
            }
        }
        .navigationTitle(project?.name ?? "Project")
        .navigationBarTitleDisplayMode(.inline)
    }

    private func content(_ project: Project) -> some View {
        List {
            Section("Build") {
                Button {
                    model.openProject = project
                    model.showsBuild = true
                } label: {
                    Label("Build Dylib", systemImage: "hammer.fill")
                        .font(.headline)
                        .foregroundStyle(.white)
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 12)
                        .background(Theme.accent, in: RoundedRectangle(cornerRadius: 12, style: .continuous))
                }
                .listRowInsets(EdgeInsets())
                .listRowBackground(Color.clear)

                NavigationLink {
                    BuildConfigurationView(projectID: project.id)
                } label: {
                    Label("Build Configuration", systemImage: "slider.horizontal.3")
                }

                NavigationLink {
                    BuildHistoryView()
                } label: {
                    Label("Build History", systemImage: "clock.arrow.circlepath")
                }
            }

            Section("Sources") {
                ForEach(project.files.filter { $0.role == .source }) { file in
                    fileRow(file, project: project)
                }
                Button {
                    newFileRole = .source
                    showsAddFile = true
                } label: {
                    Label("Add Source File", systemImage: "plus")
                }
            }

            Section("Headers") {
                ForEach(project.files.filter { $0.role == .header }) { file in
                    fileRow(file, project: project)
                }
                Button {
                    newFileRole = .header
                    showsAddFile = true
                } label: {
                    Label("Add Header File", systemImage: "plus")
                }
            }

            Section("Project") {
                LabeledContent("Language", value: project.language.displayName)
                LabeledContent("Output", value: project.settings.outputName)
                LabeledContent("Identifier", value: project.bundleIdentifier)
                LabeledContent("Created", value: project.createdAt.formatted(date: .abbreviated, time: .omitted))
            }

            Section {
                Button {
                    showsExporter = true
                } label: {
                    Label("Export Project", systemImage: "square.and.arrow.up")
                }
                Button(role: .destructive) {
                    model.delete(project)
                } label: {
                    Label("Delete Project", systemImage: "trash")
                }
            }
        }
        .sheet(isPresented: $showsAddFile) {
            NavigationStack {
                Form {
                    TextField("File name (e.g. Utilities.c)", text: $newFileName)
                        .autocorrectionDisabled()
                    Picker("Role", selection: $newFileRole) {
                        Text("Source").tag(ProjectFileRole.source)
                        Text("Header").tag(ProjectFileRole.header)
                    }
                }
                .navigationTitle("Add File")
                .navigationBarTitleDisplayMode(.inline)
                .toolbar {
                    ToolbarItem(placement: .cancellationAction) {
                        Button("Cancel") { showsAddFile = false }
                    }
                    ToolbarItem(placement: .confirmationAction) {
                        Button("Add") {
                            var updated = project
                            updated.files.append(
                                ProjectFile(
                                    name: newFileName.trimmingCharacters(in: .whitespaces),
                                    role: newFileRole,
                                    contents: newFileRole == .source ? "// New source file\n" : "#pragma once\n"))
                            updated.updatedAt = Date()
                            model.save(updated)
                            newFileName = ""
                            showsAddFile = false
                        }
                        .disabled(newFileName.trimmingCharacters(in: .whitespaces).isEmpty)
                    }
                }
            }
        }
        .sheet(isPresented: $showsExporter) {
            if let archive = try? ProjectArchive(project: project).encoded() {
                ShareLink(
                    item: archive,
                    preview: SharePreview(
                        "\(project.name).\(ProjectArchive.fileExtension)",
                        image: Image(systemName: "folder")
                    )
                )
            }
        }
    }

    private func fileRow(_ file: ProjectFile, project: Project) -> some View {
        NavigationLink {
            CodeEditorView(projectID: project.id, fileID: file.id)
        } label: {
            HStack(spacing: 10) {
                Image(systemName: file.role == .source ? "doc.text" : "doc.text.badge.gearshape")
                    .foregroundStyle(Theme.accent)
                Text(file.name)
                    .font(.body.monospaced())
                Spacer()
                Text("\(file.contents.count) bytes")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
            }
        }
        .swipeActions {
            Button(role: .destructive) {
                var updated = project
                updated.files.removeAll { $0.id == file.id }
                updated.updatedAt = Date()
                model.save(updated)
            } label: {
                Label("Delete", systemImage: "trash")
            }
        }
    }
}
