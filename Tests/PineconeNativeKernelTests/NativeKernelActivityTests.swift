import XCTest
import PineconeNativeKernel

final class NativeKernelActivityTests: XCTestCase {
    func testInterruptionPausesOnlyDisplay() {
        var state = NativeKernelActivity.active
        XCTAssertTrue(state.transition(to: .inactive))
        XCTAssertEqual(state, .inactive)
        XCTAssertFalse(state.transition(to: .inactive))
        XCTAssertTrue(state.transition(to: .active))
        XCTAssertEqual(state, .active)
    }

    func testBackgroundRemainsSuspendedUntilActive() {
        var state = NativeKernelActivity.active
        XCTAssertTrue(state.transition(to: .inactive))
        XCTAssertTrue(state.transition(to: .background))
        XCTAssertFalse(state.transition(to: .inactive))
        XCTAssertEqual(state, .background)
        XCTAssertFalse(state.transition(to: .background))
        XCTAssertTrue(state.transition(to: .active))
        XCTAssertTrue(state.transition(to: .background))
    }
}
