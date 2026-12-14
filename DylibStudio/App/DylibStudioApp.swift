import SwiftUI

@main
struct DylibStudioApp: App {
    @State private var model = AppModel()

    var body: some Scene {
        WindowGroup {
            RootView()
                .environment(model)
                .preferredColorScheme(model.settings.appearance.colorScheme)
                .tint(Theme.accent)
                .task {
                    await model.launch()
                }
        }
    }
}
