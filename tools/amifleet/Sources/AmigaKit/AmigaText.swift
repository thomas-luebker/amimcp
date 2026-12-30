// AmigaText.swift — text on the wire is ISO-8859-1, the Amiga's own charset.
//
// Decoding it as UTF-8 turns every umlaut into U+FFFD, and a path that made
// that round trip no longer names the file it came from.

import Foundation

public enum AmigaText {
    /// Every byte is a valid Latin-1 character, so this never fails or loses.
    public static func decode<S: Sequence>(_ bytes: S) -> String where S.Element == UInt8 {
        var s = String.UnicodeScalarView()
        for b in bytes { s.append(Unicode.Scalar(b)) }
        return String(s)
    }

    /// Text → Latin-1 bytes. Throws on a character the Amiga has no byte for,
    /// rather than quietly sending a different path or command.
    public static func encode(_ text: String) throws -> Data {
        var out = Data()
        // Compose first: macOS file names arrive as "u" + combining diaeresis.
        for u in text.precomposedStringWithCanonicalMapping.unicodeScalars {
            guard u.value <= 0xFF else { throw AmigaWireError.unencodable(Character(u)) }
            out.append(UInt8(u.value))
        }
        return out
    }

    /// For typed text, where dropping an unmappable character is acceptable.
    public static func encodeDropping(_ text: String) -> [UInt8] {
        text.precomposedStringWithCanonicalMapping.unicodeScalars
            .compactMap { $0.value <= 0xFF ? UInt8($0.value) : nil }
    }
}
