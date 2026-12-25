// SPDX-License-Identifier: GPL-2.0-or-later
#if os(macOS)
import Foundation
import PineconeUMLBridge
import XCTest

private final class BridgeFixtureSignals {
    let entered = DispatchSemaphore(value: 0)
    let suspending = DispatchSemaphore(value: 0)
    let settledTeardown = DispatchSemaphore(value: 0)
    let resumed = DispatchSemaphore(value: 0)
}

private let fixtureConsole: pinecone_uml_console_callback = { context, bytes, length in
    guard let context, let bytes else { return }
    let signals = Unmanaged<BridgeFixtureSignals>.fromOpaque(context).takeUnretainedValue()
    let message = String(decoding: UnsafeRawBufferPointer(start: bytes, count: length), as: UTF8.self)
    if message == "run" { signals.entered.signal() }
    if message == "settle" { signals.suspending.signal() }
    if message == "settled-teardown" { signals.settledTeardown.signal() }
    if message == "resume" { signals.resumed.signal() }
}

final class NativeKernelBridgeTests: XCTestCase {
    /// This is a host ABI fixture. It executes no Linux kernel or guest code.
    /// Its delayed admission reproduces stop requests arriving before run entry.
    func testRejectsOldABIAndRetainsCancellationAcrossAdmission() throws {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("PineconeUMLBridgeTests-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let repository = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent()
        let vendor = repository.appendingPathComponent("Sources/PineconeUMLBridge/vendor")
        let source = directory.appendingPathComponent("fixture.c")
        try #"""
        #include "KernariumRuntime.h"
        #include <stdatomic.h>
        #include <string.h>
        #include <unistd.h>
        #if FIXTURE_CURRENT_CPU
        const char pinecone_c_engine_identity[] = "Pinecone Alpine C userspace interpreter v2; fixture";
        #endif
        // Independent values measured against the pinned upstream API 43 header.
        _Static_assert(sizeof(kernarium_runtime_api) == 312, "runtime table size changed");
        _Static_assert(offsetof(kernarium_runtime_api, set_gpu_hold) == 88, "GPU hold slot changed");
        _Static_assert(offsetof(kernarium_runtime_api, cancel_touch) == 176, "cancel slot changed");
        _Static_assert(offsetof(kernarium_runtime_api, quiesce_resident) == 184, "suspend slot changed");
        _Static_assert(sizeof(kernarium_runtime_boot) == 144, "runtime boot size changed");
        _Static_assert(offsetof(kernarium_runtime_boot, rootfs_path) == 32, "rootfs offset changed");
        _Static_assert(offsetof(kernarium_runtime_boot, overlay_path) == 40, "overlay offset changed");
        _Static_assert(offsetof(kernarium_runtime_boot, session_record_path) == 96, "record offset changed");
        _Static_assert(offsetof(kernarium_runtime_boot, use_jit) == 104, "interpreter selection changed");
        static atomic_int admitted;
        static atomic_int stopped;
        static atomic_int gate = 42;
        static atomic_int settled;
        static kernarium_runtime_console_output_callback callback;
        static void *callback_context;
        static int run(void *view, const kernarium_runtime_boot *boot) {
            if (atomic_load(&gate) != 0 || boot->struct_size != sizeof(*boot) ||
                boot->use_jit || boot->auto_resize_guest != 1 || strcmp(boot->rootfs_path, "rootfs.img") ||
                strcmp(boot->overlay_path, "overlay.cow")) return -4;
            if (callback) callback(callback_context, "run", 3);
            usleep(50000);
            atomic_store(&admitted, 1);
            for (int i = 0; i < 500; i++) {
                if (atomic_load(&stopped)) return 0;
                usleep(1000);
            }
            return -4;
        }
        static void stop(void) {
            if (atomic_load(&admitted)) atomic_store(&stopped, 1);
        }
        static int settle(kernarium_runtime_settle *s) {
            if (callback) callback(callback_context, "settle", 6);
            usleep(150000);
            s->guest_storage = KERNARIUM_RUNTIME_GUEST_STORAGE_CONFIRMED;
            s->guest_suspension = KERNARIUM_RUNTIME_GUEST_SUSPENSION_SUSPENDED;
            atomic_store(&settled, 1);
            return 0;
        }
        static void resume(void) {
            if (callback) callback(callback_context, "resume", 6);
        }
        static int hold(int held) { atomic_store(&gate, held); return 1; }
        static void touch(uint32_t s, uint32_t x, uint32_t y, int p) {}
        static void cancel(uint32_t s) {}
        static void key(uint16_t k, int p) {}
        static void console(kernarium_runtime_console_output_callback c, void *p) {
            if (!c && callback && atomic_load(&settled))
                callback(callback_context, "settled-teardown", 16);
            callback = c;
            callback_context = p;
        }
        static int input(const void *b, size_t n) { return 0; }
        static const kernarium_runtime_api api = {
            .abi_version = FIXTURE_ABI, .struct_size = sizeof(kernarium_runtime_api),
            .guest_page_size = 4096, .guest_flavor = FIXTURE_GUEST,
            .run = run, .request_stop = stop, .sync = settle, .quiesce = settle,
            .resume = resume, .send_touch = touch, .send_key = key,
            .set_console_output_callback = console, .send_console_input = input,
            .cancel_touch = cancel, .quiesce_resident = settle, .set_gpu_hold = hold
        };
        const kernarium_runtime_api *kernarium_runtime_get_api_v28(void) { return &api; }
        """#.write(to: source, atomically: true, encoding: .utf8)

        func buildFixture(name: String, abi: UInt32, guest: UInt32 = 0, currentCPU: Bool = true) throws -> URL {
            let output = directory.appendingPathComponent(name + ".dylib")
            let compiler = Process()
            compiler.executableURL = URL(fileURLWithPath: "/usr/bin/clang")
            compiler.arguments = ["-dynamiclib", "-std=c11", "-I", vendor.path,
                                  "-DFIXTURE_CURRENT_CPU=\(currentCPU ? 1 : 0)", "-DFIXTURE_ABI=\(abi)", "-DFIXTURE_GUEST=\(guest)", source.path, "-o", output.path]
            try compiler.run()
            compiler.waitUntilExit()
            XCTAssertEqual(compiler.terminationStatus, 0)
            return output
        }

        let signals = BridgeFixtureSignals()
        func create(path: URL) -> (Int32, OpaquePointer?) {
            path.path.withCString { runtimePath in
                "rootfs.img".withCString { rootfsPath in
                    "overlay.cow".withCString { overlayPath in
                        var configuration = pinecone_uml_configuration()
                        configuration.runtime_executable_path = runtimePath
                        configuration.rootfs_path = rootfsPath
                        configuration.overlay_path = overlayPath
                        configuration.memory_mib = 512
                        configuration.processor_count = 1
                        configuration.width = 720
                        configuration.height = 1280
                        configuration.dots_per_inch = 240
                        var result: OpaquePointer?
                        var error = [CChar](repeating: 0, count: 512)
                        let status = pinecone_uml_create(&configuration, fixtureConsole,
                            Unmanaged.passUnretained(signals).toOpaque(), &result, &error, error.count)
                        return (status, result)
                    }
                }
            }
        }

        let old = try buildFixture(name: "old", abi: pinecone_uml_runtime_api_version() - 1)
        let rejected = create(path: old)
        XCTAssertLessThan(rejected.0, 0)
        XCTAssertNil(rejected.1)
        let unsupported = try buildFixture(name: "unsupported", abi: pinecone_uml_runtime_api_version(), guest: 1)
        let mismatched = create(path: unsupported)
        XCTAssertLessThan(mismatched.0, 0)
        XCTAssertNil(mismatched.1)
        let legacy = try buildFixture(name: "legacy", abi: pinecone_uml_runtime_api_version(), currentCPU: false)
        let wrongCPU = create(path: legacy)
        XCTAssertLessThan(wrongCPU.0, 0)
        XCTAssertNil(wrongCPU.1)
        let current = try buildFixture(name: "current", abi: pinecone_uml_runtime_api_version())
        let created = create(path: current)
        XCTAssertEqual(created.0, 0)
        let session = try XCTUnwrap(created.1)
        defer { XCTAssertEqual(pinecone_uml_destroy(session), 0) }
        XCTAssertLessThan(pinecone_uml_run(session, nil), 0)
        XCTAssertEqual(pinecone_uml_set_gpu_hold(session, 1), -1)
        XCTAssertEqual(pinecone_uml_set_gpu_hold(session, 0), -1)
        let finished = expectation(description: "Cancelled fixture returned")
        let suspended = expectation(description: "Borrowed suspension call returned")
        DispatchQueue.global().async {
            let status = pinecone_uml_run(session, UnsafeMutableRawPointer(bitPattern: 1))
            XCTAssertTrue(status == 0 || status == -ECANCELED)
            finished.fulfill()
        }
        XCTAssertEqual(signals.entered.wait(timeout: .now() + 1), .success)
        XCTAssertEqual(pinecone_uml_destroy(session), -EBUSY)
        DispatchQueue.global().async {
            var report = pinecone_uml_settle()
            XCTAssertEqual(pinecone_uml_quiesce_resident(session, &report), 0)
            XCTAssertEqual(report.guest_storage, 1)
            XCTAssertEqual(report.guest_suspension, 1)
            suspended.fulfill()
        }
        XCTAssertEqual(signals.suspending.wait(timeout: .now() + 1), .success)
        // Stop before its 50 ms admission delay has elapsed. An unlatched
        // implementation would drop this and return the fixture's -4 timeout.
        pinecone_uml_request_stop(session)
        XCTAssertEqual(pinecone_uml_set_gpu_hold(session, 0), -ECANCELED)
        pinecone_uml_resume(session)
        XCTAssertEqual(signals.resumed.wait(timeout: .now()), .timedOut)
        wait(for: [suspended, finished], timeout: 2)
        XCTAssertEqual(signals.settledTeardown.wait(timeout: .now() + 1), .success)
        var report = pinecone_uml_settle()
        XCTAssertEqual(pinecone_uml_quiesce_resident(session, &report), -ENODEV)
        XCTAssertEqual(pinecone_uml_run(session, UnsafeMutableRawPointer(bitPattern: 1)), -ECANCELED)
    }
}
#endif
