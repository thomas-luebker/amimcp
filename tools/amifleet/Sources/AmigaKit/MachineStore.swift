// MachineStore.swift — the saved machine list. Names and addresses live in
// UserDefaults; the tokens live in the macOS keychain, one item per machine.

import Foundation
import Security

public struct Machine: Identifiable, Hashable, Sendable {
    public var id: UUID
    public var name: String
    public var host: String
    public var port: UInt16
    public var token: String

    public init(id: UUID = UUID(), name: String, host: String,
                port: UInt16 = 7846, token: String = "") {
        self.id = id; self.name = name; self.host = host
        self.port = port; self.token = token
    }

    public var client: AmigaClient { AmigaClient(host: host, port: port, token: token) }
}

public struct KeychainError: LocalizedError {
    public let status: OSStatus
    public init(status: OSStatus) { self.status = status }
    public var errorDescription: String? {
        Language.t("Keychain", "Schlüsselbund") + ": \(SecCopyErrorMessageString(status, nil) as String? ?? "error \(status)")"
    }
}

public protocol TokenStoring {
    /// The token, or nil when none is stored. Throws when it can't be read.
    func read(_ id: UUID) throws -> String?
    func write(_ token: String, for id: UUID, label: String) throws
    func delete(_ id: UUID) throws
}

public struct KeychainTokenStore: TokenStoring {
    let service: String
    public init(service: String = "amifleet agent token") { self.service = service }

    private func query(_ id: UUID) -> [CFString: Any] {
        [kSecClass: kSecClassGenericPassword,
         kSecAttrService: service, kSecAttrAccount: id.uuidString]
    }

    public func read(_ id: UUID) throws -> String? {
        var q = query(id)
        q[kSecReturnData] = true
        var out: CFTypeRef?
        let st = SecItemCopyMatching(q as CFDictionary, &out)
        if st == errSecItemNotFound { return nil }
        guard st == errSecSuccess, let data = out as? Data else { throw KeychainError(status: st) }
        return String(decoding: data, as: UTF8.self)
    }

    public func write(_ token: String, for id: UUID, label: String) throws {
        let data = Data(token.utf8)
        var st = SecItemUpdate(query(id) as CFDictionary, [kSecValueData: data] as CFDictionary)
        if st == errSecItemNotFound {
            var q = query(id)
            q[kSecValueData] = data
            q[kSecAttrLabel] = "amifleet: \(label)"
            st = SecItemAdd(q as CFDictionary, nil)
        }
        guard st == errSecSuccess else { throw KeychainError(status: st) }
    }

    public func delete(_ id: UUID) throws {
        let st = SecItemDelete(query(id) as CFDictionary)
        guard st == errSecSuccess || st == errSecItemNotFound else { throw KeychainError(status: st) }
    }
}

public final class MachineStore {
    /// What goes into UserDefaults. `token` is only ever set by versions that
    /// predate the keychain, or while the keychain refuses to take it.
    private struct Record: Codable {
        var id: UUID
        var name: String
        var host: String
        var port: UInt16
        var token: String?
    }

    private static let key = "amifleet.machines"
    private let defaults: UserDefaults
    private let tokens: TokenStoring
    /// Last known keychain contents, so an unrelated save touches nothing.
    private var stored: [UUID: String] = [:]
    /// Items that exist but could not be read; an empty token must not wipe them.
    private var unreadable: Set<UUID> = []
    /// The last keychain problem, for the UI; nil when all is well.
    public private(set) var problem: String?

    public init(defaults: UserDefaults = .standard, tokens: TokenStoring = KeychainTokenStore()) {
        self.defaults = defaults; self.tokens = tokens
    }

    public func load() -> [Machine] {
        problem = nil
        guard let data = defaults.data(forKey: Self.key),
              let records = try? JSONDecoder().decode([Record].self, from: data) else { return [] }
        var migrate = false
        let machines = records.map { r -> Machine in
            var token = ""
            if let old = r.token {
                token = old
                migrate = true
            } else {
                do {
                    token = try tokens.read(r.id) ?? ""
                    stored[r.id] = token
                } catch {
                    unreadable.insert(r.id)
                    problem = error.localizedDescription
                }
            }
            return Machine(id: r.id, name: r.name, host: r.host, port: r.port, token: token)
        }
        if migrate {
            let readProblem = problem
            save(machines)
            problem = problem ?? readProblem
        }
        return machines
    }

    public func save(_ machines: [Machine]) {
        problem = nil
        let records = machines.map { m -> Record in
            var r = Record(id: m.id, name: m.name, host: m.host, port: m.port)
            if unreadable.contains(m.id) && m.token.isEmpty { return r }
            guard m.token != stored[m.id] ?? "" || unreadable.contains(m.id) else { return r }
            do {
                if m.token.isEmpty { try tokens.delete(m.id) }
                else { try tokens.write(m.token, for: m.id, label: m.name) }
                stored[m.id] = m.token
                unreadable.remove(m.id)
            } catch {
                // Losing the token would be worse than where it was before.
                r.token = m.token
                problem = error.localizedDescription
            }
            return r
        }
        if let data = try? JSONEncoder().encode(records) { defaults.set(data, forKey: Self.key) }
    }

    /// Drop the token of a machine that was removed from the list.
    public func forgetToken(of id: UUID) {
        do { try tokens.delete(id) } catch { problem = error.localizedDescription }
        stored[id] = nil
        unreadable.remove(id)
    }
}
