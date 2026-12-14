import Foundation
import Observation
import SwiftUI

// MARK: - Settings

enum AppearanceMode: String, Codable, CaseIterable, Identifiable {
    case system, dark, light
    var id: String { rawValue }

    var label: String {
        switch self {
        case .system: "System"
        case .dark: "Dark"
        case .light: "Light"
        }
    }

    var colorScheme: ColorScheme? {
        switch self {
        case .system: nil
        case .dark: .dark
        case .light: .light
        }
    }
}

/// What the person chose in Settings; persisted in UserDefaults.
struct AppSettings: Codable, Equatable {
    var appearance: AppearanceMode = .system
    /// macOS runner image: macos-15, macos-26, …
    var runner: String = "macos-15"
    /// Xcode app name on the runner; empty means the image default.
    var xcode: String = ""
    var defaultDeploymentTarget: String = "16.0"
    var defaultConfiguration: BuildConfigurationKind = .release
    /// The build repository chosen during setup.
    var buildRepository: String = ""
    var buildRepositoryOwner: String = ""

    static let defaultsKey = "app.settings"

    static func load() -> AppSettings {
        guard let data = UserDefaults.standard.data(forKey: defaultsKey),
            let settings = try? JSONDecoder().decode(AppSettings.self, from: data)
        else { return AppSettings() }
        return settings
    }

    func save() {
        if let data = try? JSONEncoder().encode(self) {
            UserDefaults.standard.set(data, forKey: Self.defaultsKey)
        }
    }
}

// MARK: - The application spine

@MainActor
@Observable
final class AppModel {
    var settings = AppSettings.load()
    var setupState = SetupState.load()
    var account: GitHubAccount?
    var projects: [Project] = []
    var artifacts: [StoredArtifact] = []

    /// Which main tab shows.
    var selectedTab: Tab = .dashboard

    /// Sheets the shell presents.
    var showsNewProject = false
    var showsSetup = false
    var showsBuild = false

    /// The project opened in the editor.
    var openProject: Project?

    let projectStore = ProjectStore()
    let artifactStore = ArtifactStore()
    let keychain = KeychainStore(service: "dev.dylibstudio.token")

    private(set) var hasLaunched = false

    enum Tab: String, CaseIterable, Identifiable {
        case dashboard, projects, artifacts, settings
        var id: String { rawValue }

        var title: String {
            switch self {
            case .dashboard: "Home"
            case .projects: "Projects"
            case .artifacts: "Artifacts"
            case .settings: "Settings"
            }
        }

        var symbol: String {
            switch self {
            case .dashboard: "square.grid.2x2.fill"
            case .projects: "folder.fill"
            case .artifacts: "shippingbox.fill"
            case .settings: "gearshape.fill"
            }
        }
    }

    // MARK: - Launch

    func launch() async {
        guard !hasLaunched else { return }
        hasLaunched = true
        projectStore.prepareWorkspace()
        artifactStore.prepareWorkspace()
        reloadProjects()
        reloadArtifacts()
        account = GitHubAccount.load(keychain: keychain)
        if !setupState.isComplete {
            showsSetup = true
        }
    }

    func reloadProjects() {
        projects = projectStore.loadAll()
    }

    func reloadArtifacts() {
        artifacts = artifactStore.loadAll()
    }

    func persistSettings() {
        settings.save()
    }

    func persistSetup() {
        setupState.save()
    }

    // MARK: - GitHub

    func makeClient() throws -> GitHubAPIClient {
        guard let account, let token = keychain.read() else {
            throw GitHubError.unauthorized
        }
        return GitHubAPIClient(credentials: .init(token: token))
    }

    func signIn(token: String) async throws -> GitHubModels.User {
        let client = GitHubAPIClient(credentials: .init(token: token))
        let user = try await client.fetchUser()
        keychain.write(token)
        account = GitHubAccount(login: user.login)
        account?.save()
        return user
    }

    func signOut() {
        keychain.delete()
        account = nil
        GitHubAccount.clear()
    }

    // MARK: - Projects

    @discardableResult
    func createProject(name: String, language: SourceLanguage) -> Project {
        var project = ProjectTemplates.makeProject(name: name, language: language)
        project.settings.deploymentTarget = settings.defaultDeploymentTarget
        project.settings.configuration = settings.defaultConfiguration
        projectStore.save(project)
        reloadProjects()
        return project
    }

    func save(_ project: Project) {
        projectStore.save(project)
        reloadProjects()
        if openProject?.id == project.id {
            openProject = project
        }
    }

    func delete(_ project: Project) {
        projectStore.delete(project)
        reloadProjects()
    }

    func importArchive(_ data: Data) throws -> Project {
        let project = try ProjectArchive.decode(data).project
        projectStore.save(project)
        reloadProjects()
        return project
    }
}

// MARK: - Persisted setup state

extension SetupState {
    private static let key = "app.setupState"

    static func load() -> SetupState {
        guard let data = UserDefaults.standard.data(forKey: key),
            let state = try? JSONDecoder().decode(SetupState.self, from: data)
        else { return SetupState() }
        return state
    }

    func save() {
        if let data = try? JSONEncoder().encode(self) {
            UserDefaults.standard.set(data, forKey: Self.key)
        }
    }
}

/// The connected GitHub identity; the token itself lives in the Keychain and
/// is never part of this record.
struct GitHubAccount: Codable, Equatable {
    var login: String

    private static let key = "app.githubAccount"

    static func load(keychain: KeychainStore) -> GitHubAccount? {
        guard keychain.read() != nil else { return nil }
        guard let data = UserDefaults.standard.data(forKey: key),
            let account = try? JSONDecoder().decode(GitHubAccount.self, from: data)
        else { return nil }
        return account
    }

    func save() {
        if let data = try? JSONEncoder().encode(self) {
            UserDefaults.standard.set(data, forKey: Self.key)
        }
    }

    static func clear() {
        UserDefaults.standard.removeObject(forKey: key)
    }
}
