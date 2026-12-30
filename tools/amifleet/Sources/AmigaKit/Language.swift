// Language.swift — English and German, side by side at the place of use:
//
//     t("Refresh", "Aktualisieren")
//
// No string tables or resource bundles, so it works the same from `swift run`
// and from the packaged app, and switches without a restart.

import Foundation

public enum Language: String, Sendable {
    case en, de

    /// What the user picked in Settings.
    public enum Setting: String, CaseIterable, Identifiable, Sendable {
        case system, de, en
        public var id: String { rawValue }

        public var language: Language {
            switch self {
            case .system: return Language.system
            case .de: return .de
            case .en: return .en
            }
        }

        /// Tell macOS too: its own menu items and dialogs follow this at the
        /// next launch. For `system` the override is removed again.
        public func apply(to defaults: UserDefaults = .standard) {
            if self == .system { defaults.removeObject(forKey: "AppleLanguages") }
            else { defaults.set([rawValue], forKey: "AppleLanguages") }
        }
    }

    public static let defaultsKey = "amifleet.language"

    /// The best match for the user's preferred languages; English if none fits.
    static var system: Language {
        best(for: UserDefaults.standard.stringArray(forKey: "AppleLanguages") ?? [])
    }
    static func best(for preferred: [String]) -> Language {
        for tag in preferred {
            if let l = Language(rawValue: String(tag.prefix { $0 != "-" && $0 != "_" })) { return l }
        }
        return .en
    }

    public static var current: Language {
        (UserDefaults.standard.string(forKey: defaultsKey).flatMap(Setting.init) ?? .system).language
    }

    public func callAsFunction(_ en: String, _ de: String) -> String { self == .de ? de : en }

    /// In the current language, for code outside a view.
    public static func t(_ en: String, _ de: String) -> String { current(en, de) }
}

/// `strerror`, with German for the errors a switched-off Amiga produces.
func posixText(_ code: Int32) -> String {
    let de: [Int32: String] = [
        ECONNREFUSED: "Verbindung abgelehnt", EHOSTDOWN: "Rechner ist aus",
        EHOSTUNREACH: "Rechner nicht erreichbar", ENETUNREACH: "Netzwerk nicht erreichbar",
        ENETDOWN: "Netzwerk ist aus", ETIMEDOUT: "Zeitüberschreitung",
        ECONNRESET: "Verbindung vom Amiga getrennt", EPIPE: "Verbindung getrennt",
        EAGAIN: "keine Antwort",
    ]
    let en = String(cString: strerror(code))
    return Language.t(en, de[code] ?? en)
}
