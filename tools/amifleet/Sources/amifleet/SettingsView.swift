// SettingsView.swift — the Settings window (⌘,): theme and language.

import SwiftUI
import AmigaKit

struct SettingsView: View {
    @Environment(\.theme) private var theme
    @Environment(\.language) private var t
    @AppStorage(Theme.defaultsKey) private var themeSetting = Theme.standard
    @AppStorage(Language.defaultsKey) private var languageSetting = Language.Setting.system

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Grid(alignment: .leading, horizontalSpacing: 12, verticalSpacing: 10) {
                GridRow {
                    Text(t("Theme", "Theme")).font(theme.font())
                    Picker("", selection: $themeSetting) {
                        ForEach(Theme.allCases) { Text($0.name).tag($0) }
                    }
                }
                GridRow {
                    Text(t("Language", "Sprache")).font(theme.font())
                    Picker("", selection: $languageSetting) {
                        Text(t("System language", "Systemsprache")).tag(Language.Setting.system)
                        Text("Deutsch").tag(Language.Setting.de)
                        Text("English").tag(Language.Setting.en)
                    }
                    .onChange(of: languageSetting) { $0.apply() }
                }
            }
            .labelsHidden()
            Text(t("macOS's own menu items change language the next time amifleet starts.",
                   "Die Standardmenüs von macOS wechseln die Sprache beim nächsten Start von amifleet."))
                .font(theme.font(10)).foregroundColor(theme.secondaryText)
                .fixedSize(horizontal: false, vertical: true)
        }
        .foregroundColor(theme.text)
        .padding(20)
        .frame(width: 380)
        .background(theme.background)
        .navigationTitle(t("Settings", "Einstellungen"))
    }
}
