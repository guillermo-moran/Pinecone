// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import PineconeUMLBridge

private final class NativeKernelConsole {
    let receive: (Data) -> Void
    private let queue = DispatchQueue(label: "Pinecone.NativeKernel.Console")

    init(receive: @escaping (Data) -> Void) { self.receive = receive }

    func deliver(_ bytes: UnsafeRawPointer, count: Int) {
        let data = Data(bytes: bytes, count: count)
        queue.async { [self] in receive(data) }
    }

    func drain() { queue.sync {} }
}

private let nativeKernelConsoleCallback: pinecone_uml_console_callback = { context, bytes, length in
    guard let context, let bytes, length > 0 else { return }
    Unmanaged<NativeKernelConsole>.fromOpaque(context).takeUnretainedValue()
        .deliver(bytes, count: length)
}

public struct NativeKernelSettle: Sendable {
    public let failedHostFlushCount: Int32
    public let guestStorage: UInt32
    public let guestSuspension: UInt32
    public var storageConfirmed: Bool { guestStorage == 1 }
    public var guestSuspended: Bool { guestSuspension == 1 }
    public var guestAbsent: Bool { guestStorage == 2 }
}

/// One native UML guest session. Run off the main thread while the MTKView stays
/// alive on the application's main run loop. A stopped session is not reusable.
public final class NativeKernelSession: @unchecked Sendable {
    public let configuration: NativeKernelConfiguration
    private let handle: OpaquePointer
    private let console: NativeKernelConsole

    public init(configuration: NativeKernelConfiguration,
                consoleOutput: @escaping (Data) -> Void) throws {
        try configuration.validate()
        self.configuration = configuration
        console = NativeKernelConsole(receive: consoleOutput)
        let paths: [String?] = [configuration.runtimeExecutableURL.path,
                                configuration.rootfsURL?.path, configuration.overlayURL?.path]
        let strings = paths.map { $0.flatMap { strdup($0) } }
        defer { strings.forEach { if let pointer = $0 { free(pointer) } } }
        guard !zip(paths, strings).contains(where: { $0.0 != nil && $0.1 == nil }) else {
            throw NativeKernelError.runtime("Could not retain native kernel paths", -12)
        }
        var request = pinecone_uml_configuration()
        request.memory_mib = configuration.memoryMiB
        request.processor_count = configuration.processorCount
        request.width = configuration.width
        request.height = configuration.height
        request.dots_per_inch = configuration.dotsPerInch
        request.runtime_executable_path = strings[0].map { UnsafePointer<CChar>($0) }
        request.rootfs_path = strings[1].map { UnsafePointer<CChar>($0) }
        request.overlay_path = strings[2].map { UnsafePointer<CChar>($0) }
        var result: OpaquePointer?
        var error = [CChar](repeating: 0, count: 2048)
        let status = pinecone_uml_create(&request, nativeKernelConsoleCallback,
            Unmanaged.passUnretained(console).toOpaque(), &result, &error, error.count)
        guard status == 0, let result else {
            throw NativeKernelError.runtime(String(cString: error), status)
        }
        handle = result
    }

    deinit { _ = pinecone_uml_destroy(handle) }

    /// Returns the runtime's exit status. Verify desktop readiness separately.
    @discardableResult public func run(metalView: UnsafeMutableRawPointer? = nil) throws -> Int32 {
        guard let metalView else {
            throw NativeKernelError.invalidConfiguration("Native kernel boot requires a live MTKView and the application's main run loop.")
        }
        let status = pinecone_uml_run(handle, metalView)
        console.drain()
        guard status >= 0 else {
            if status == -3 {
                throw NativeKernelError.runtime("The native runtime refused this boot. If a guest was force-stopped, fully close and reopen Pinecone before retrying.", status)
            }
            throw NativeKernelError.runtime("Native kernel run ended with an error", status)
        }
        return status
    }

    public func requestStop() { pinecone_uml_request_stop(handle) }

    @discardableResult public func sendConsoleInput(_ text: String) throws -> Int32 {
        try sendConsoleInput(Data(text.utf8))
    }

    @discardableResult public func sendConsoleInput(_ data: Data) throws -> Int32 {
        let status = data.withUnsafeBytes { bytes in
            pinecone_uml_send_console(handle, bytes.baseAddress, bytes.count)
        }
        guard status >= 0 else {
            throw NativeKernelError.runtime("Native kernel console input was refused", status)
        }
        return status
    }

    public func sendTouch(slot: UInt32, x: UInt32, y: UInt32, pressed: Bool) {
        pinecone_uml_send_touch(handle, slot, x, y, pressed ? 1 : 0)
    }

    public func cancelTouch(slot: UInt32) { pinecone_uml_cancel_touch(handle, slot) }

    public func sendKey(code: UInt16, pressed: Bool) {
        pinecone_uml_send_key(handle, code, pressed ? 1 : 0)
    }

    /// Performs the upstream bounded writeback, trim and system-suspend waits.
    /// Call off the main thread. Inspect the guest's explicit confirmation.
    public func quiesceResident() throws -> NativeKernelSettle {
        var report = pinecone_uml_settle()
        let status = pinecone_uml_quiesce_resident(handle, &report)
        guard status >= 0 else {
            throw NativeKernelError.runtime("Native kernel suspension was refused", status)
        }
        return NativeKernelSettle(failedHostFlushCount: status,
            guestStorage: report.guest_storage, guestSuspension: report.guest_suspension)
    }

    public func resume() { pinecone_uml_resume(handle) }

    /// Serialize ordinary holds and releases. An immediate hold may interrupt
    /// a pending camera wait. Returns the upstream gate status (1, 0 or -1),
    /// or -ECANCELED after stop. Before run, remembers the desired gate for
    /// admission and returns -1 because no guest has started.
    @discardableResult public func setGPUHeld(_ held: Bool, immediately: Bool = false) -> Int32 {
        pinecone_uml_set_gpu_hold(handle, held ? (immediately ? 2 : 1) : 0)
    }

    public static var runtimeAPIVersion: UInt32 { pinecone_uml_runtime_api_version() }
}
