import XCTest
@testable import AmigaKit

final class LanguageTests: XCTestCase {
    func testSystemLanguageMatching() {
        XCTAssertEqual(Language.best(for: ["de-DE"]), .de)
        XCTAssertEqual(Language.best(for: ["en-GB", "de-DE"]), .en)
        XCTAssertEqual(Language.best(for: ["fr-FR", "de-AT"]), .de)
        XCTAssertEqual(Language.best(for: ["fr-FR"]), .en)
        XCTAssertEqual(Language.best(for: []), .en)
    }

    func testSettingOverridesAndReleasesTheSystemLanguage() {
        let suite = "amifleet.tests.\(UUID().uuidString)"
        let d = UserDefaults(suiteName: suite)!
        defer { d.removePersistentDomain(forName: suite) }
        Language.Setting.de.apply(to: d)
        XCTAssertEqual(d.persistentDomain(forName: suite)?["AppleLanguages"] as? [String], ["de"])
        Language.Setting.system.apply(to: d)
        XCTAssertNil(d.persistentDomain(forName: suite)?["AppleLanguages"])
    }
}
