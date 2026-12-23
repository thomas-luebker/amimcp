// Theme.swift — how amifleet is dressed: Workbench 1.2, Workbench 3, or plain
// macOS. Views ask the theme for a role ("text", "card"), never for a colour,
// and get it from the environment so open windows restyle in place.

import SwiftUI
import AmigaKit

enum Theme: String, CaseIterable, Identifiable {
    case workbench12 = "wb12", workbench3 = "wb3", macOS = "macos"

    static let defaultsKey = "amifleet.theme"
    static let standard = Theme.workbench3
    static var saved: Theme {
        UserDefaults.standard.string(forKey: defaultsKey).flatMap(Theme.init) ?? standard
    }

    var id: String { rawValue }
    var name: String {
        switch self {
        case .workbench12: return "Workbench 1.2"
        case .workbench3: return "Workbench 3"
        case .macOS: return "macOS"
        }
    }

    /// The Workbenches have one fixed palette; macOS follows the system's
    /// light/dark setting. Set app-wide so sheets, alerts and text fields match.
    var appearance: NSAppearance? {
        switch self {
        case .workbench12: return NSAppearance(named: .darkAqua)
        case .workbench3: return NSAppearance(named: .aqua)
        case .macOS: return nil
        }
    }

    // ---- palettes --------------------------------------------------------

    /// The four colours of a Kickstart 1.x screen.
    enum WB1 {
        static let blue = Color(red: 0, green: 0x55 / 255, blue: 0xAA / 255)
        static let white = Color.white
        static let black = Color(red: 0, green: 0, blue: 0x22 / 255)
        static let orange = Color(red: 1, green: 0x88 / 255, blue: 0)
    }
    enum WB3 {
        static let gray = Color(red: 0.66, green: 0.66, blue: 0.66)
        static let darkGray = Color(red: 0.45, green: 0.45, blue: 0.45)
        static let blue = Color(red: 0.0, green: 0.33, blue: 0.67)
        static let lightEdge = Color.white
        static let darkEdge = Color(red: 0.22, green: 0.22, blue: 0.22)
        static let amber = Color(red: 1.0, green: 0.72, blue: 0.2)
    }

    private func pick(_ wb1: Color, _ wb3: Color, _ mac: Color) -> Color {
        switch self {
        case .workbench12: return wb1
        case .workbench3: return wb3
        case .macOS: return mac
        }
    }

    // ---- roles -----------------------------------------------------------

    var background: Color { pick(WB1.blue, WB3.gray, Color(nsColor: .windowBackgroundColor)) }
    var card: Color { pick(WB1.blue, WB3.gray, Color(nsColor: .controlBackgroundColor)) }
    var text: Color { pick(WB1.white, .black, .primary) }
    var secondaryText: Color { pick(WB1.white.opacity(0.75), WB3.darkEdge, .secondary) }
    var accent: Color { pick(WB1.orange, WB3.blue, .accentColor) }
    var disabled: Color { pick(WB1.white.opacity(0.5), WB3.darkGray, Color(nsColor: .tertiaryLabelColor)) }
    var error: Color { pick(WB1.orange, .red, .red) }
    var warning: Color { pick(WB1.orange, WB3.amber, .orange) }
    /// A heading inside a list.
    var section: Color { pick(WB1.black.opacity(0.35), WB3.darkGray.opacity(0.25), Color.primary.opacity(0.06)) }
    /// The drawer beside the VNC screen.
    var sidebar: Color { pick(WB1.blue, WB3.blue.opacity(0.5), .clear) }
    var sidebarText: Color { pick(WB1.white, .white, .primary) }
    /// Behind the Amiga's picture; text on it is white in every theme.
    var backdrop: Color { pick(WB1.black, WB3.darkEdge.opacity(0.6), Color(white: 0.12)) }
    var toast: Color { pick(WB1.blue, WB3.blue.opacity(0.92), Color.black.opacity(0.75)) }
    var outline: Color { pick(WB1.white, WB3.darkEdge, Color.white.opacity(0.2)) }

    /// A recessed area holding content; `lightness` only matters on Workbench 3.
    func inset(_ lightness: Double) -> Color {
        pick(WB1.blue, .white.opacity(lightness), Color(nsColor: .textBackgroundColor))
    }

    var titleText: Color { pick(WB1.blue, .white, .primary) }
    var secondaryTitleText: Color { pick(WB1.blue, .white.opacity(0.8), .secondary) }

    /// Labels: Topaz-ish on a Workbench, the system font on macOS.
    func font(_ size: CGFloat = 12) -> Font {
        self == .macOS ? .system(size: size + 1) : mono(size)
    }
    /// Shell input and output, aligned in columns in every theme.
    func mono(_ size: CGFloat = 12) -> Font {
        .system(size: size, weight: self == .macOS ? .regular : .medium, design: .monospaced)
    }
}

// ---- getting the theme into the views ------------------------------------

private struct ThemeKey: EnvironmentKey { static let defaultValue = Theme.standard }

extension EnvironmentValues {
    var theme: Theme {
        get { self[ThemeKey.self] }
        set { self[ThemeKey.self] = newValue }
    }
}

private struct LanguageKey: EnvironmentKey { static let defaultValue = Language.en }

extension EnvironmentValues {
    /// Views read this as `t` and call it: `t("Add…", "Hinzufügen…")`.
    var language: Language {
        get { self[LanguageKey.self] }
        set { self[LanguageKey.self] = newValue }
    }
}

/// Put on the root of every window: hands it the theme and the language.
private struct ThemedWindow: ViewModifier {
    @AppStorage(Theme.defaultsKey) private var theme = Theme.standard
    @AppStorage(Language.defaultsKey) private var language = Language.Setting.system
    func body(content: Content) -> some View {
        content.environment(\.theme, theme)
            .environment(\.language, language.language)
            .onAppear { NSApp.appearance = theme.appearance }
            .onChange(of: theme) { NSApp.appearance = $0.appearance }
    }
}

/// The Theme submenu of the View menu.
struct ThemeCommands: Commands {
    @AppStorage(Theme.defaultsKey) private var theme = Theme.standard
    var body: some Commands {
        CommandGroup(before: .toolbar) {
            Picker("Theme", selection: $theme) {
                ForEach(Theme.allCases) { Text($0.name).tag($0) }
            }
            Divider()
        }
    }
}

// ---- title bars ----------------------------------------------------------

private struct TitleBar: ViewModifier {
    @Environment(\.theme) private var theme
    let active: Bool
    @Environment(\.colorScheme) private var colorScheme

    func body(content: Content) -> some View {
        content
        // The 1.x bar is white in an otherwise dark window: system controls
        // on it (checkboxes, segments) need their light variant.
        .environment(\.colorScheme, theme == .workbench12 ? .light : colorScheme)
        .background {
            switch theme {
            case .workbench12:
                // The 1.x drag bar: white, with two blue stripes behind the title.
                Theme.WB1.white.overlay {
                    VStack(spacing: 4) {
                        ForEach(0..<2, id: \.self) { _ in Theme.WB1.blue.frame(height: 3) }
                    }
                    .padding(.horizontal, 4)
                    .opacity(active ? 1 : 0.25)
                }
            case .workbench3: active ? Theme.WB3.blue : Theme.WB3.darkGray
            case .macOS: Rectangle().fill(.bar)
            }
        }
    }
}

private struct TitleText: ViewModifier {
    @Environment(\.theme) private var theme
    let secondary: Bool

    func body(content: Content) -> some View {
        content
            .foregroundColor(secondary ? theme.secondaryTitleText : theme.titleText)
            .padding(.horizontal, theme == .workbench12 ? 3 : 0)
            .background(theme == .workbench12 ? Theme.WB1.white : .clear)   // interrupt the stripes
    }
}

// ---- borders -------------------------------------------------------------

/// The edge of a panel. Workbench 3 embosses it: light on top/left, dark on
/// bottom/right, or the inverse for a sunken look.
private struct Bevel: ViewModifier {
    @Environment(\.theme) private var theme
    let sunken: Bool

    func body(content: Content) -> some View {
        let radius: CGFloat = theme == .macOS ? (sunken ? 6 : 12) : 0
        content
            .clipShape(RoundedRectangle(cornerRadius: radius, style: .continuous))
            .overlay {
                switch theme {
                case .workbench12: Rectangle().strokeBorder(Theme.WB1.white, lineWidth: 2)
                case .workbench3: Emboss(sunken: sunken)
                case .macOS:
                    RoundedRectangle(cornerRadius: radius, style: .continuous)
                        .strokeBorder(Color(nsColor: .separatorColor), lineWidth: 1)
                }
            }
    }
}

private struct Emboss: View {
    let sunken: Bool
    var body: some View {
        GeometryReader { geo in
            let w = geo.size.width, h = geo.size.height
            Path { p in
                p.move(to: .init(x: 0, y: h)); p.addLine(to: .zero)
                p.addLine(to: .init(x: w, y: 0))
            }
            .stroke(sunken ? Theme.WB3.darkEdge : Theme.WB3.lightEdge, lineWidth: 2)
            Path { p in
                p.move(to: .init(x: w, y: 0)); p.addLine(to: .init(x: w, y: h))
                p.addLine(to: .init(x: 0, y: h))
            }
            .stroke(sunken ? Theme.WB3.lightEdge : Theme.WB3.darkEdge, lineWidth: 2)
        }
        .allowsHitTesting(false)
    }
}

// ---- buttons -------------------------------------------------------------

private struct WorkbenchButtonStyle: ButtonStyle {
    @Environment(\.theme) private var theme
    @Environment(\.isEnabled) private var isEnabled

    func makeBody(configuration: Configuration) -> some View {
        let inverted = theme == .workbench12 && configuration.isPressed
        configuration.label
            .font(theme.font())
            .foregroundColor(inverted ? Theme.WB1.black : theme.text)
            .opacity(isEnabled ? 1 : 0.45)
            .padding(.horizontal, 10).padding(.vertical, 4)
            .background(inverted ? Theme.WB1.orange : theme.background)
            .bevel(sunken: configuration.isPressed)
    }
}

private struct ThemedButton: ViewModifier {
    @Environment(\.theme) private var theme

    func body(content: Content) -> some View {
        if theme != .macOS {
            content.buttonStyle(WorkbenchButtonStyle())
        } else {
            #if compiler(>=6.2)
            if #available(macOS 26, *) { content.buttonStyle(.glass) }
            else { content.buttonStyle(.bordered) }
            #else
            content.buttonStyle(.bordered)
            #endif
        }
    }
}

/// A boxed text field: the system's on macOS, a sunken gadget on a Workbench.
private struct ThemedField: ViewModifier {
    @Environment(\.theme) private var theme

    func body(content: Content) -> some View {
        if theme == .macOS {
            content.textFieldStyle(.roundedBorder)
        } else {
            content.textFieldStyle(.plain).font(theme.font()).foregroundColor(theme.text)
                .padding(.horizontal, 6).padding(.vertical, 4)
                .background(theme.inset(0.7))
                .bevel(sunken: true)
        }
    }
}

extension View {
    func themedField() -> some View { modifier(ThemedField()) }
    func themedWindow() -> some View { modifier(ThemedWindow()) }
    func titleBar(active: Bool = true) -> some View { modifier(TitleBar(active: active)) }
    func titleText(secondary: Bool = false) -> some View { modifier(TitleText(secondary: secondary)) }
    func bevel(sunken: Bool = false) -> some View { modifier(Bevel(sunken: sunken)) }
    func themedButton() -> some View { modifier(ThemedButton()) }
}
