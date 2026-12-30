import XCTest
@testable import AmigaKit

/// AmigaClient against tls_agent.py on localhost.
final class TransportTests: XCTestCase {
    private final class Agent {
        let process = Process()
        private let input = Pipe(), log: URL, dir: URL

        init(port: UInt16, mode: String) throws {
            dir = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
            try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            log = dir.appendingPathComponent("log")
            FileManager.default.createFile(atPath: log.path, contents: nil)
            process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
            let script = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
                .appendingPathComponent("tls_agent.py").path
            process.arguments = ["python3", script, String(port), mode, dir.path]
            process.standardInput = input
            process.standardOutput = try FileHandle(forWritingTo: log)
            try process.run()
            let deadline = Date().addingTimeInterval(15)
            while !lines.contains("ready") {
                guard process.isRunning, Date() < deadline else { throw XCTSkip("tls_agent.py did not start") }
                usleep(50_000)
            }
        }
        var lines: [String] {
            ((try? String(contentsOf: log, encoding: .utf8)) ?? "").split(separator: "\n").map(String.init)
        }
        func frames(_ kind: String) -> [String] { lines.filter { $0.hasPrefix(kind + " ") } }
        func stop() {
            process.terminate(); process.waitUntilExit()
            try? FileManager.default.removeItem(at: dir)
        }
    }

    private var port: UInt16 = 0
    private var agent: Agent?
    private var client: AmigaClient { AmigaClient(host: "127.0.0.1", port: port, token: "geheim") }

    override func setUp() { port = UInt16.random(in: 20000...48000) }
    override func tearDown() { agent?.stop(); client.forgetCertificate() }

    private func start(_ mode: String) throws {
        agent?.stop(); agent = nil
        agent = try Agent(port: port, mode: mode)
    }

    func testUmlautsOnTheWire() async throws {
        try start("plain")
        let names = try await client.listDir("Work:Bücher").map(\.name)
        XCTAssertEqual(names, ["Bücher", "Grüße.txt"])
        XCTAssertEqual(agent!.frames("plain").last, "plain 5 576f726b3a42fc63686572")
        let (_, out) = try await client.exec("Echo Größe")
        XCTAssertEqual(out, "Echo Größe")
    }

    func testPlainOnlyAgentStillWorks() async throws {
        try start("plain")
        _ = try await client.ping()
        XCTAssertEqual(AmigaClient.tlsStatus(host: "127.0.0.1", port: port), false)
        XCTAssertFalse(client.hasPinnedCertificate)
    }

    func testTLSIsUsedAndPinned() async throws {
        try start("tls")
        _ = try await client.ping()
        XCTAssertEqual(AmigaClient.tlsStatus(host: "127.0.0.1", port: port), true)
        XCTAssertTrue(client.hasPinnedCertificate)
        XCTAssertEqual(agent!.frames("plain"), [])
    }

    func testChangedCertificateIsRefusedWithoutFallback() async throws {
        try start("tls")
        _ = try await client.ping()
        try start("tls")                                // same port, new certificate
        do { _ = try await client.ping(); XCTFail("accepted a changed certificate") }
        catch TLSError.certificateChanged {}
        XCTAssertEqual(agent!.frames("plain") + agent!.frames("tls"), [])
        client.forgetCertificate()
        _ = try await client.ping()
        XCTAssertEqual(agent!.frames("plain"), [])
    }

    func testPinnedAgentIsNeverSpokenToInClear() async throws {
        try start("tls")
        _ = try await client.ping()
        try start("plain")                              // TLS port gone
        do { _ = try await client.ping(); XCTFail("fell back to plain") } catch {}
        XCTAssertEqual(agent!.frames("plain"), [])
        client.forgetCertificate()
        _ = try await client.ping()
        XCTAssertEqual(agent!.frames("plain").count, 2)
    }

    func testOfflineAtFirstContactDoesNotDisableTLS() async throws {
        do { _ = try await client.ping(); XCTFail("nobody is listening") } catch {}
        try start("tls")
        _ = try await client.ping()
        XCTAssertEqual(agent!.frames("plain"), [])
    }

    func testCommandIsNotRepeatedAfterDrop() async throws {
        try start("drop")
        do { _ = try await client.exec("Delete x"); XCTFail("no answer was sent") } catch {}
        XCTAssertEqual(agent!.frames("tls").filter { $0.hasPrefix("tls 2 ") }.count, 1)
        XCTAssertEqual(agent!.frames("plain"), [])
    }

    func testSilentAgentTimesOut() async throws {
        try start("hang")
        let t0 = Date()
        do { _ = try await client.ping(timeout: 1); XCTFail("no answer was sent") } catch {}
        XCTAssertLessThan(Date().timeIntervalSince(t0), 4)
    }

    func testMuteTLSPortFallsBackWhenUnpinned() async throws {
        try start("mute")
        _ = try await client.ping(timeout: 1)
        XCTAssertEqual(agent!.frames("plain").count, 2)
    }
}
