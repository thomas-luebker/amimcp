import XCTest
@testable import AmigaKit

final class TextTests: XCTestCase {
    func testRoundTripsEveryByte() throws {
        let all = Data((0...255).map { UInt8($0) })
        XCTAssertEqual(try AmigaText.encode(AmigaText.decode(all)), all)
    }

    func testComposesMacFileNames() throws {
        XCTAssertEqual(try AmigaText.encode("u\u{308}"), Data([0xFC]))
        XCTAssertEqual(AmigaText.encodeDropping("a\u{308}€b"), [0xE4, 0x62])
    }

    func testRejectsWhatLatin1Lacks() {
        XCTAssertThrowsError(try AmigaText.encode("5 €"))
    }
}
