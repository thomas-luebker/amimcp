import XCTest
@testable import AmigaKit

private final class FakeTokens: TokenStoring {
    var items: [UUID: String] = [:]
    var broken = false
    var writes = 0
    func check() throws { if broken { throw KeychainError(status: errSecAuthFailed) } }
    func read(_ id: UUID) throws -> String? { try check(); return items[id] }
    func write(_ t: String, for id: UUID, label: String) throws { try check(); writes += 1; items[id] = t }
    func delete(_ id: UUID) throws { try check(); items[id] = nil }
}

final class MachineStoreTests: XCTestCase {
    private let suite = "amifleet.tests.\(UUID().uuidString)"
    private var defaults: UserDefaults!
    private let tokens = FakeTokens()
    private let id = UUID()

    override func setUp() { defaults = UserDefaults(suiteName: suite) }
    override func tearDown() { defaults.removePersistentDomain(forName: suite) }

    private var raw: String {
        String(decoding: defaults.data(forKey: "amifleet.machines") ?? Data(), as: UTF8.self)
    }
    private func store() -> MachineStore { MachineStore(defaults: defaults, tokens: tokens) }
    private func seedOldFormat() {
        defaults.set(Data(#"[{"id":"\#(id)","name":"A4000","host":"10.0.0.2","port":7846,"token":"geheim"}]"#.utf8),
                     forKey: "amifleet.machines")
    }

    func testMigratesOldTokens() {
        seedOldFormat()
        XCTAssertEqual(store().load().first?.token, "geheim")
        XCTAssertEqual(tokens.items[id], "geheim")
        XCTAssertFalse(raw.contains("geheim"))
        XCTAssertTrue(raw.contains("A4000"))
        XCTAssertEqual(store().load().first?.token, "geheim")
    }

    func testFailedMigrationKeepsTokenAndRetries() {
        seedOldFormat()
        tokens.broken = true
        let s = store()
        XCTAssertEqual(s.load().first?.token, "geheim")
        XCTAssertNotNil(s.problem)
        XCTAssertTrue(raw.contains("geheim"))
        tokens.broken = false
        _ = store().load()
        XCTAssertEqual(tokens.items[id], "geheim")
        XCTAssertFalse(raw.contains("geheim"))
    }

    func testUnreadableTokenIsNotWiped() {
        store().save([Machine(id: id, name: "x", host: "h", token: "geheim")])
        tokens.broken = true
        let s = store()
        var list = s.load()
        XCTAssertNotNil(s.problem)
        tokens.broken = false
        list[0].name = "renamed"
        s.save(list)
        XCTAssertEqual(tokens.items[id], "geheim")
    }

    func testEditClearAndForget() {
        let s = store()
        var m = Machine(id: id, name: "x", host: "h", token: "a")
        s.save([m]); s.save([m])
        XCTAssertEqual(tokens.writes, 1)
        m.token = "b"; s.save([m])
        XCTAssertEqual(tokens.items[id], "b")
        m.token = ""; s.save([m])
        XCTAssertNil(tokens.items[id])
        m.token = "c"; s.save([m])
        s.save([]); s.forgetToken(of: id)
        XCTAssertNil(tokens.items[id])
    }

    func testRealKeychain() throws {
        let k = KeychainTokenStore(service: suite)
        defer { try? k.delete(id) }
        XCTAssertNil(try k.read(id))
        try k.write("grün", for: id, label: "test")
        try k.write("blau", for: id, label: "test")
        XCTAssertEqual(try k.read(id), "blau")
        try k.delete(id)
        XCTAssertNil(try k.read(id))
    }
}
