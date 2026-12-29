import Foundation
import XCTest

final class HostTouchRoutingTests: XCTestCase {
    func testLinuxRuntimeRoutesTouchesOnlyToVirtIO() throws {
        // The iOS runtime is outside the SwiftPM targets. This is a source contract,
        // not a substitute for the host's Linux runtime integration smoke test.
        let root = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let source = try String(contentsOf: root.appendingPathComponent(
            "Apps/iOS/MobileOSHost/Sources/MobileOSHostModel.swift"), encoding: .utf8)
        let start = try XCTUnwrap(source.range(of: "private final class LinuxConsoleRuntime:"))
        let runtime = String(source[start.lowerBound...])
        XCTAssertNotNil(runtime.range(
            of: #"machine\s*\.\s*virtioInput\s*\.\s*enqueueTouches\s*\(\s*touches\s*\)"#,
            options: .regularExpression))
        XCTAssertNil(runtime.range(of: #"machine\s*\.\s*touch\s*\.\s*enqueue\s*\("#,
                                   options: .regularExpression),
                     "Linux must not retain a second, unconsumed legacy touch queue")
    }
}
