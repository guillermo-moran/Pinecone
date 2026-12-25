import Foundation
import XCTest
import PineconeNativeKernel

final class NativeDisplayLayoutTests: XCTestCase {
    func testFoldRoundTripUsesAvailableAreaAndCapsWork() throws {
        let front = CGSize(width: 340, height: 602)
        let inner = CGSize(width: 680, height: 904)
        let compact = try XCTUnwrap(NativeDisplayLayout(points: front))
        let open = try XCTUnwrap(NativeDisplayLayout(points: inner))
        XCTAssertEqual(compact.width, 400)
        XCTAssertGreaterThan(open.width, compact.width)
        XCTAssertEqual(compact, NativeDisplayLayout(points: front))
        for size in [front, inner, CGSize(width: 464, height: 672),
                     CGSize(width: 672, height: 464), CGSize(width: 852, height: 356),
                     CGSize(width: 428, height: 327), CGSize(width: 1366, height: 1024)] {
            let layout = try XCTUnwrap(NativeDisplayLayout(points: size))
            XCTAssertEqual(layout.width % 8, 0)
            XCTAssertLessThanOrEqual(layout.width * layout.height, 720 * 1280)
            let rect = NativeDisplayLayout.viewport(in: CGRect(origin: .zero, size: size),
                                                    drawable: layout.pixels, guest: layout.pixels)
            XCTAssertEqual(rect.width, size.width, accuracy: 1)
            XCTAssertEqual(rect.height, size.height, accuracy: 1)
            let lowerRight = CGPoint(x: size.width - 1, y: size.height - 1)
            let contact = try XCTUnwrap(NativeDisplayLayout.contact(at: lowerRight, in: rect))
            XCTAssertGreaterThan(contact.x, 32_600)
            XCTAssertGreaterThan(contact.y, 32_600)
        }
    }

    func testInFlightModeChangeIgnoresBarsAndMapsGuestCoordinates() throws {
        // The layer resizes first. The guest may still have its portrait mode.
        let bounds = CGRect(x: 10, y: 20, width: 800, height: 800)
        let portrait = CGSize(width: 400, height: 800)
        for drawable in [portrait, bounds.size] {
            let rect = NativeDisplayLayout.viewport(in: bounds, drawable: drawable, guest: portrait)
            XCTAssertEqual(rect, CGRect(x: 210, y: 20, width: 400, height: 800))
            XCTAssertNil(NativeDisplayLayout.contact(at: CGPoint(x: 209, y: 80), in: rect))
            XCTAssertNil(NativeDisplayLayout.contact(at: CGPoint(x: 610, y: 80), in: rect))
            let center = try XCTUnwrap(NativeDisplayLayout.contact(at: CGPoint(x: 410, y: 420), in: rect))
            XCTAssertEqual(center.x, 16384)
            XCTAssertEqual(center.y, 16384)
        }
        let applied = NativeDisplayLayout.viewport(in: bounds, drawable: bounds.size, guest: bounds.size)
        XCTAssertEqual(NativeDisplayLayout.contact(at: CGPoint(x: 10, y: 20), in: applied)?.x, 0)
        XCTAssertEqual(NativeDisplayLayout.contact(at: CGPoint(x: 809.999, y: 819.999), in: applied)?.y, 32767)
    }

    func testLandscapeCoverLeavesSpaceForTheLauncherAndKeyboard() throws {
        let landscape = try XCTUnwrap(NativeDisplayLayout(points: CGSize(width: 590, height: 430)))
        // The width rounds down by at most seven pixels for CVT.
        XCTAssertGreaterThanOrEqual(landscape.height, 554)
        XCTAssertLessThanOrEqual(landscape.height, 560)
        let unfolded = try XCTUnwrap(NativeDisplayLayout(points: CGSize(width: 944, height: 628)))
        XCTAssertEqual(unfolded.pixels, CGSize(width: 944, height: 628))
    }

    func testInvalidTransientSizes() {
        XCTAssertNil(NativeDisplayLayout(points: .zero))
        XCTAssertNil(NativeDisplayLayout(points: CGSize(width: 10, height: -1)))
        XCTAssertNil(NativeDisplayLayout(points: CGSize(width: CGFloat.nan, height: 40)))
        XCTAssertNil(NativeDisplayLayout(points: CGSize(width: 10, height: CGFloat.infinity)))
        XCTAssertNil(NativeDisplayLayout.contact(at: .zero, in: .zero))
    }
}
