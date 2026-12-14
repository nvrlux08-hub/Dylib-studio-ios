import SwiftUI

/// The design language: Liquid Glass on the controls layer, deep materials in
/// the content layer, SF Mono for code. Everything visual funnels through here
/// so the app speaks with one voice.
enum Theme {
    static let codeFont = UIFont.monospacedSystemFont(ofSize: 13, weight: .regular)
    static let codeFontSwiftUI = Font.system(size: 13, design: .monospaced)

    /// Accent: a professional tool blue-violet.
    static let accent = Color(red: 0.36, green: 0.42, blue: 0.98)

    // MARK: - Liquid Glass (controls layer)

    /// Glass for a prominent control such as the Build Dylib button.
    static func glassControl<S: Shape>(_ shape: S = .capsule) -> some ViewModifier {
        GlassControlModifier(shape: shape)
    }
}

private struct GlassControlModifier<S: Shape>: ViewModifier {
    let shape: S

    func body(content: Content) -> some View {
        content.glassEffect(.regular.interactive(), in: shape)
    }
}

/// Groups nearby glass controls so they render as one surface.
struct GlassBar<Content: View>: View {
    @ViewBuilder var content: () -> Content

    var body: some View {
        GlassEffectContainer(spacing: 12) {
            HStack(spacing: 12) { content() }
        }
    }
}

/// A card for content (not controls): material, continuous corners, hairline.
struct Card<Content: View>: View {
    var padding: CGFloat = 16
    @ViewBuilder var content: () -> Content

    var body: some View {
        content()
            .padding(padding)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(.thinMaterial, in: RoundedRectangle(cornerRadius: 18, style: .continuous))
            .overlay(
                RoundedRectangle(cornerRadius: 18, style: .continuous)
                    .strokeBorder(.white.opacity(0.08), lineWidth: 0.5)
            )
    }
}

/// The stage list row of a build: status glyph, title, detail.
struct StageRow: View {
    let stage: BuildStage
    let isCurrent: Bool
    let isDone: Bool
    let detail: String

    var body: some View {
        HStack(spacing: 12) {
            ZStack {
                Circle()
                    .fill(isDone ? Theme.accent : Color.secondary.opacity(0.18))
                    .frame(width: 26, height: 26)
                if isDone {
                    Image(systemName: "checkmark")
                        .font(.system(size: 11, weight: .bold))
                        .foregroundStyle(.white)
                } else if isCurrent {
                    ProgressView().controlSize(.small)
                } else {
                    Circle().fill(.secondary.opacity(0.4)).frame(width: 7, height: 7)
                }
            }
            VStack(alignment: .leading, spacing: 2) {
                Text(stage.title)
                    .font(.subheadline.weight(isCurrent ? .semibold : .regular))
                if !detail.isEmpty {
                    Text(detail)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
            }
            .foregroundStyle(isDone || isCurrent ? .primary : .secondary)
            Spacer(minLength: 0)
        }
        .accessibilityElement(children: .combine)
    }
}

/// Monospaced log surface.
struct LogView: View {
    let text: String

    var body: some View {
        ScrollViewReader { proxy in
            ScrollView {
                Text(text.isEmpty ? "Build output will appear here." : text)
                    .font(Theme.codeFontSwiftUI)
                    .foregroundStyle(text.isEmpty ? .secondary : .primary)
                    .textSelection(.enabled)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(12)
                    .id("log-bottom")
            }
            .background(Color.black.opacity(0.25), in: RoundedRectangle(cornerRadius: 12, style: .continuous))
            .onChange(of: text) {
                proxy.scrollTo("log-bottom", anchor: .bottom)
            }
        }
    }
}
