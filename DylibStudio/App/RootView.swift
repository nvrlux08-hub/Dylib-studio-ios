import SwiftUI
import DylibStudioCore

/// The app shell: the first-launch wizard until setup completes, then the
/// four-tab workspace. Toolbars are native, so on iOS 26 they carry the
/// system Liquid Glass automatically.
struct RootView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        Group {
            if model.setupState.isComplete && !model.showsSetup {
                workspace
            } else {
                SetupWizardView()
            }
        }
    }

    private var workspace: some View {
        TabView(selection: Binding(get: { model.selectedTab }, set: { model.selectedTab = $0 })) {
            DashboardView()
                .tabItem { Label(AppModel.Tab.dashboard.title, systemImage: AppModel.Tab.dashboard.symbol) }
                .tag(AppModel.Tab.dashboard)
            ProjectsView()
                .tabItem { Label(AppModel.Tab.projects.title, systemImage: AppModel.Tab.projects.symbol) }
                .tag(AppModel.Tab.projects)
            ArtifactsView()
                .tabItem { Label(AppModel.Tab.artifacts.title, systemImage: AppModel.Tab.artifacts.symbol) }
                .tag(AppModel.Tab.artifacts)
            SettingsView()
                .tabItem { Label(AppModel.Tab.settings.title, systemImage: AppModel.Tab.settings.symbol) }
                .tag(AppModel.Tab.settings)
        }
        .sheet(isPresented: Binding(get: { model.showsNewProject }, set: { model.showsNewProject = $0 })) {
            NewProjectView()
        }
        .sheet(isPresented: Binding(get: { model.showsBuild }, set: { model.showsBuild = $0 })) {
            BuildProgressView()
        }
    }
}
