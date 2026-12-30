// TLSTransport.swift — the encrypted transport for the amimcp wire protocol.
//
// Pure Swift, no dependencies: Network.framework (NWConnection + NWProtocolTLS).
// The agent's cert is self-signed, so we pin it trust-on-first-use — the first
// answer from an agent records the cert's SHA-256, and every later connection
// must present the same one (a changed fingerprint is refused, like SSH). A
// pinned agent is never spoken to unencrypted again until its pin is forgotten.
//
// The public protocol above is spoken byte-for-byte inside the TLS tunnel; this
// just replaces "connect + send + recv" with an encrypted channel. NWConnection
// is callback-based, so each call blocks the caller on a semaphore — the wire
// client is synchronous by design (see AmigaWire), and callers are already off
// the main actor.

import Foundation
import Network
import CryptoKit

/// Remembers which agents have no TLS, so they aren't probed on the TLS port
/// before every single request. Re-checked now and then: the listener may
/// simply have come up later than the plain one.
enum TLSAvailability {
    private static let lock = NSLock()
    private static var works: [String: Bool] = [:]
    private static var plainUntil: [String: Date] = [:]
    static let recheckAfter: TimeInterval = 300

    static func shouldTry(_ host: String, _ port: UInt16) -> Bool {
        lock.lock(); defer { lock.unlock() }
        guard let until = plainUntil["\(host):\(port)"] else { return true }
        return Date() >= until
    }
    static func recordTLS(_ host: String, _ port: UInt16) {
        lock.lock(); defer { lock.unlock() }
        works["\(host):\(port)"] = true
        plainUntil["\(host):\(port)"] = nil
    }
    static func recordPlain(_ host: String, _ port: UInt16) {
        lock.lock(); defer { lock.unlock() }
        works["\(host):\(port)"] = false
        plainUntil["\(host):\(port)"] = Date().addingTimeInterval(recheckAfter)
    }
    static func reset(_ host: String, _ port: UInt16) {
        lock.lock(); defer { lock.unlock() }
        works["\(host):\(port)"] = nil
        plainUntil["\(host):\(port)"] = nil
    }
    static func status(_ host: String, _ port: UInt16) -> Bool? {
        lock.lock(); defer { lock.unlock() }
        return works["\(host):\(port)"]
    }
}

/// Trust-on-first-use fingerprint store, persisted so pins survive relaunches.
/// Keyed by host:port; pins written by older versions carry the bare host.
enum TOFUStore {
    private static let key = "amikit.tls.pins"
    private static let lock = NSLock()

    private static func load() -> [String: String] {
        UserDefaults.standard.dictionary(forKey: key) as? [String: String] ?? [:]
    }

    static func pin(host: String, port: UInt16) -> String? {
        lock.lock(); defer { lock.unlock() }
        let pins = load()
        return pins["\(host):\(port)"] ?? pins[host]
    }

    /// Record a first-seen fingerprint. False if a different one is pinned.
    static func commit(host: String, port: UInt16, fingerprint: String) -> Bool {
        lock.lock(); defer { lock.unlock() }
        var pins = load()
        if let known = pins["\(host):\(port)"] ?? pins[host] { return known == fingerprint }
        pins["\(host):\(port)"] = fingerprint
        UserDefaults.standard.set(pins, forKey: key)
        return true
    }

    static func forget(host: String, port: UInt16) {
        lock.lock(); defer { lock.unlock() }
        var pins = load()
        pins["\(host):\(port)"] = nil
        pins[host] = nil
        UserDefaults.standard.set(pins, forKey: key)
    }
}

enum TLSError: LocalizedError {
    /// The tunnel could not be opened. `offline`: the machine itself is
    /// unreachable, as opposed to reachable but not speaking TLS.
    case unavailable(String, offline: Bool)
    case certificateChanged

    var errorDescription: String? {
        switch self {
        case .unavailable(let why, _): return why
        case .certificateChanged:
            return Language.t("TLS certificate changed! Agent reinstalled? Right-click → Forget certificate", "TLS-Zertifikat geändert! Agent neu installiert? Rechtsklick → Zertifikat vergessen")
        }
    }
}

final class TLSTransport {
    private let conn: NWConnection
    private let queue = DispatchQueue(label: "amikit.tls")
    private let host: String
    private let port: UInt16
    private let timeout: TimeInterval
    private let peer = Peer()

    /// What the verify block saw. Written on `queue` before the handshake
    /// completes, read by the caller after it.
    private final class Peer { var fingerprint = ""; var changed = false }
    private final class Box<T> { var value: T; init(_ v: T) { value = v } }

    /// `timeout` bounds the handshake and each send/receive, like the plain
    /// path's socket timeouts.
    init(host: String, port: UInt16, timeout: TimeInterval) {
        self.host = host; self.port = port; self.timeout = timeout
        let tls = NWProtocolTLS.Options()
        sec_protocol_options_set_min_tls_protocol_version(tls.securityProtocolOptions, .TLSv12)
        // Trust-on-first-use pinning: verify the leaf cert's SHA-256 ourselves.
        let pinned = TOFUStore.pin(host: host, port: port)
        sec_protocol_options_set_verify_block(tls.securityProtocolOptions, { [peer] _, trust, complete in
            let secTrust = sec_trust_copy_ref(trust).takeRetainedValue()
            guard let chain = SecTrustCopyCertificateChain(secTrust) as? [SecCertificate],
                  let leaf = chain.first else { complete(false); return }
            let der = SecCertificateCopyData(leaf) as Data
            peer.fingerprint = SHA256.hash(data: der).map { String(format: "%02X", $0) }.joined()
            peer.changed = pinned != nil && pinned != peer.fingerprint
            complete(!peer.changed)
        }, queue)

        let tcp = NWProtocolTCP.Options()
        tcp.noDelay = true
        // A dead address should not use up the whole budget before the plain
        // attempt; the slow part on a 68k is the handshake, not the connect.
        tcp.connectionTimeout = 3
        conn = NWConnection(host: NWEndpoint.Host(host), port: NWEndpoint.Port(rawValue: port)!,
                            using: NWParameters(tls: tls, tcp: tcp))
    }

    /// Connect and finish the TLS handshake, or throw a `TLSError`.
    func open() throws {
        let sem = DispatchSemaphore(value: 0)
        let failure = Box<NWError?>(nil)
        conn.stateUpdateHandler = { [conn] state in
            switch state {
            case .ready:
                conn.stateUpdateHandler = nil
                sem.signal()
            case .failed(let e), .waiting(let e):
                conn.stateUpdateHandler = nil
                failure.value = e
                sem.signal()
            default: break
            }
        }
        conn.start(queue: queue)
        if sem.wait(timeout: .now() + timeout) == .timedOut {
            conn.cancel()
            throw TLSError.unavailable(Language.t("TLS connect timed out", "TLS-Verbindung: Zeitüberschreitung"), offline: false)
        }
        guard let e = failure.value else { return }
        conn.cancel()
        if peer.changed { throw TLSError.certificateChanged }
        if case .posix(let code) = e {
            let offline: [POSIXErrorCode] = [.EHOSTDOWN, .EHOSTUNREACH, .ENETDOWN, .ENETUNREACH, .ETIMEDOUT]
            throw TLSError.unavailable(Language.t("connect: \(posixText(code.rawValue))", "Verbinden: \(posixText(code.rawValue))"),
                                       offline: offline.contains(code))
        }
        throw TLSError.unavailable("\(e)", offline: false)
    }

    /// Remember this peer's certificate; throws if another one got in first.
    func commitPin() throws {
        guard TOFUStore.commit(host: host, port: port, fingerprint: peer.fingerprint) else {
            throw TLSError.certificateChanged
        }
    }

    func send(_ data: Data) throws {
        let sem = DispatchSemaphore(value: 0)
        let failure = Box<NWError?>(nil)
        conn.send(content: data, completion: .contentProcessed { failure.value = $0; sem.signal() })
        try wait(sem, "send")
        if let e = failure.value { throw AmigaWireError.unreachable(Language.t("send failed: \(e.localizedDescription)", "Senden fehlgeschlagen: \(e.localizedDescription)")) }
    }

    /// Read exactly `n` bytes (TLS records may split across receives).
    func recvExact(_ n: Int) throws -> Data {
        var out = Data(); out.reserveCapacity(n)
        while out.count < n {
            let sem = DispatchSemaphore(value: 0)
            let got = Box<(data: Data?, error: NWError?)>((nil, nil))
            conn.receive(minimumIncompleteLength: 1, maximumLength: n - out.count) { d, _, _, e in
                got.value = (d, e)
                sem.signal()
            }
            try wait(sem, "recv")
            if let chunk = got.value.data, !chunk.isEmpty { out.append(chunk); continue }
            if let e = got.value.error {
                throw AmigaWireError.unreachable(Language.t("recv failed: \(e.localizedDescription)", "Empfang fehlgeschlagen: \(e.localizedDescription)"))
            }
            throw AmigaWireError.unreachable(Language.t("connection closed mid-frame", "Verbindung mitten in der Antwort getrennt"))
        }
        return out
    }

    private func wait(_ sem: DispatchSemaphore, _ what: String) throws {
        if sem.wait(timeout: .now() + timeout) == .timedOut {
            conn.cancel()
            throw AmigaWireError.unreachable(Language.t("\(what) timed out", "Keine Antwort (Zeitüberschreitung)"))
        }
    }

    func close() { conn.cancel() }
}
