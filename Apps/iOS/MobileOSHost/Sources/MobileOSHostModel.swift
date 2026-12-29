import ARM64VizCore
import PineconeNativeKernel
import Combine
import Darwin
import Foundation
import Metal

private func linuxConsoleBootArguments() -> String {
    let arguments = [
        "console=ttyAMA0",
        "root=/dev/vda",
        "rw",
        "rootwait",
        "rdinit=/init",
        "earlycon=pl011,mmio32,0x9000000",
        "loglevel=7",
        "ignore_loglevel",
        "print-fatal-signals=1",
        "printk.time=1",
        "pinecone.unix_time=\(Int64(Date().timeIntervalSince1970))"
    ]
    return arguments.joined(separator: " ")
}

@MainActor
final class HostPerformanceFeed: ObservableObject {
    struct Snapshot: Equatable, Sendable {
        let steps: Int
        let nativeSteps: Int
        let fallbackSteps: Int
        let summary: String
    }

    @Published private(set) var snapshot = Snapshot(
        steps: 0,
        nativeSteps: 0,
        fallbackSteps: 0,
        summary: ""
    )

    func update(
        steps: Int,
        nativeSteps: Int,
        fallbackSteps: Int,
        summary: String
    ) {
        snapshot = Snapshot(
            steps: steps,
            nativeSteps: nativeSteps,
            fallbackSteps: fallbackSteps,
            summary: summary
        )
    }

    func reset() {
        snapshot = Snapshot(
            steps: 0,
            nativeSteps: 0,
            fallbackSteps: 0,
            summary: ""
        )
    }
}

// Only the visible console observes UART batches. Frame traces must not
// invalidate the SwiftUI hierarchy containing the Metal view.
@MainActor
final class HostTerminalFeed: ObservableObject {
    @Published fileprivate(set) var text = ""
}

@MainActor
final class MobileOSHostModel: ObservableObject {
    let terminal = HostTerminalFeed()
    @Published private(set) var linuxReport: LinuxHostReport?
    @Published private(set) var status: HostStatus = .idle
    @Published private(set) var lastError: String?
    @Published private(set) var lastStopReason: String?
    @Published private(set) var nativeLifecycleNotice: String?
    @Published private(set) var displayTouchLog: [String] = []
    @Published private(set) var isPhoshReady = false
    let displayFeed = GuestDisplayFeed()
    let performanceFeed = HostPerformanceFeed()

    private var runtime: LinuxConsoleRuntime?
    private var nativeKernelSession: NativeKernelSession?
    private var nativeLifecycleTask: Task<Void, Never>?
    private var nativeEmergencyLifecycleTask: Task<Void, Never>?
    private var activity = NativeKernelActivity.active
    @Published private(set) var nativeKernelDisplay: NativeKernelMetalView?
    private var bootTask: Task<Void, Never>?
    private var runTask: Task<Void, Never>?
    private var displayTask: Task<Void, Never>?
    private var cleanupTask: Task<Void, Never>?
    private var uartCoalescer: UARTCoalescer?
    private var runIdentifier: UInt64 = 0
    private var cleanupIdentifier: UInt64 = 0
    private var filesystemLoadingMessagePrinted = false
    @Published private var phoshLaunchCommandSent = false
    private var pendingTerminalControlBytes: [UInt8] = []

    private static let terminalLimit = 64_000
    // Limit SwiftUI layout work during verbose serial output.
    private static let terminalFlushIntervalNanoseconds: UInt64 = 250_000_000
    private static let bootRunSliceSteps = 40_000
    private static let interactiveRunSliceSteps = 1_000_000
    private static let idleRunSliceSteps = 4_000
    private static let pendingInputRunSliceSteps = 2_000_000
    private static let bootProgressIntervalNanoseconds: UInt64 = 250_000_000
    private static let interactiveProgressIntervalNanoseconds: UInt64 = 2_000_000_000
    private static let cursorPositionQuery = Array("\u{001B}[6n".utf8)
    private static let cursorPositionReply = Array("\u{001B}[1;1R".utf8)

    enum HostStatus: String {
        case idle = "Idle"
        case booting = "Booting"
        case running = "Running"
        case stopped = "Stopped"
        case failed = "Failed"
    }

    var hasShellPrompt: Bool {
        runtime?.hasSeenShellPrompt ?? false
    }

    var terminalPromptLabel: String {
        if nativeKernelDisplay != nil {
            return "Native Linux console"
        }
        return hasShellPrompt ? "arm64viz-root #" : "ttyAMA0"
    }

    var canSendTerminalInput: Bool {
        status == .running && (nativeKernelSession != nil || hasShellPrompt)
    }

    func bootAlpine(viewport: CGSize) async {
        stop()
        let activeRunIdentifier = runIdentifier
        status = .booting
        await waitForCleanupToFinish()
        // Stop or a newer reset may have superseded this boot during teardown.
        guard activeRunIdentifier == runIdentifier else { return }
        lastError = nil
        lastStopReason = nil
        nativeLifecycleNotice = nil
        performanceFeed.update(
            steps: 0,
            nativeSteps: 0,
            fallbackSteps: 0,
            summary: "loading guest image"
        )
        linuxReport = nil
        terminal.text = ""
#if targetEnvironment(simulator)
        if let uartLogURL = Self.simulatorUARTLogURL {
            try? FileManager.default.removeItem(at: uartLogURL)
        }
#endif
        if let performanceLogURL = Self.performanceLogURL {
            try? FileManager.default.removeItem(at: performanceLogURL)
        }
        filesystemLoadingMessagePrinted = false
        phoshLaunchCommandSent = false
        isPhoshReady = false
        pendingTerminalControlBytes.removeAll(keepingCapacity: true)
        displayTouchLog.removeAll(keepingCapacity: false)
        displayFeed.reset()

        let uartCoalescer = UARTCoalescer(
            intervalNanoseconds: Self.terminalFlushIntervalNanoseconds
        ) { [weak self] bytes in
            await self?.appendUART(bytes, runIdentifier: activeRunIdentifier)
        }
        self.uartCoalescer = uartCoalescer

        let searchDirectories = Self.nativeKernelSearchDirectories
        if NativeKernelArtifacts.shouldUseNativeKernel(
            searchDirectories: searchDirectories
        ) {
            startNativeKernel(searchDirectories: searchDirectories, viewport: viewport,
                              runIdentifier: activeRunIdentifier, uartCoalescer: uartCoalescer)
            return
        }

        bootTask = Task.detached(priority: .userInitiated) { [weak self, uartCoalescer] in
            do {
                try Task.checkCancellation()
                let bundle = try MobileOSHostModel.loadBundledAlpineArtifacts()

                try Task.checkCancellation()
                let runtime = try LinuxConsoleRuntime(
                    artifacts: bundle.artifacts,
                    diskPersistenceURL: bundle.diskPersistenceURL,
                    bootArguments: bundle.bootArguments
                ) { bytes in
                    uartCoalescer.append(bytes)
                }

                try Task.checkCancellation()
                let report = MobileOSHostModel.makeLinuxReport(
                    from: runtime.loadResult,
                    bundle: bundle,
                    backendName: runtime.backendName
                )
                await self?.finishBootPreparation(
                    runtime: runtime,
                    linuxReport: report,
                    runIdentifier: activeRunIdentifier
                )
            } catch is CancellationError {
                return
            } catch {
                await self?.recordBootFailure(
                    runIdentifier: activeRunIdentifier,
                    error: String(describing: error)
                )
            }
        }
    }

    nonisolated private static var nativeKernelSearchDirectories: [URL] {
        var roots: [URL] = []
        if let path = ProcessInfo.processInfo.environment["PINECONE_NATIVE_KERNEL_ASSETS"] {
            roots.append(URL(fileURLWithPath: path, isDirectory: true))
        }
        if let documents = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first {
            roots.append(documents.appendingPathComponent("NativeKernel", isDirectory: true))
        }
        if let resources = Bundle.main.resourceURL {
            roots.append(resources.appendingPathComponent("NativeKernel", isDirectory: true))
        }
        return roots
    }

    nonisolated private static func nativeKernelStateDirectory() throws -> URL {
        guard let documents = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first else {
            throw VMError.deviceError("The Pinecone Documents directory is unavailable")
        }
        return documents.appendingPathComponent("NativeKernelState", isDirectory: true)
            .appendingPathComponent(NativeKernelGuest.alpine.rawValue, isDirectory: true)
    }

    private func startNativeKernel(
        searchDirectories: [URL],
        viewport: CGSize,
        runIdentifier: UInt64,
        uartCoalescer: UARTCoalescer
    ) {
        do {
            let configuration = try NativeKernelArtifacts.discover(
                guest: .alpine,
                searchDirectories: searchDirectories,
                frameworksDirectory: Bundle.main.privateFrameworksURL,
                stateDirectory: try Self.nativeKernelStateDirectory(),
                display: NativeDisplayLayout(points: viewport)
            )
            let session = try NativeKernelSession(configuration: configuration) { data in
                uartCoalescer.append(Array(data))
            }
            let display = NativeKernelMetalView(
                initialSize: CGSize(width: CGFloat(configuration.width), height: CGFloat(configuration.height))
            )
            display.sendContact = { [weak session] slot, x, y, phase in
                if phase == .cancel {
                    session?.cancelTouch(slot: slot)
                } else {
                    session?.sendTouch(slot: slot, x: x, y: y, pressed: phase.isDown)
                }
            }
            nativeKernelDisplay = display
            nativeKernelSession = session
            performanceFeed.update(steps: 0, nativeSteps: 0, fallbackSteps: 0,
                                   summary: "Native UML kernel · userspace interpreter · \(configuration.runtimeExecutableURL.lastPathComponent)")
            display.attachedToWindow = { [weak self, weak display] in
                guard let self, let display, self.runIdentifier == runIdentifier else { return }
                self.startNativeKernelRunner(session, display: display, runIdentifier: runIdentifier)
            }
        } catch {
            recordBootFailure(runIdentifier: runIdentifier, error: String(describing: error))
        }
    }

    private func startNativeKernelRunner(
        _ session: NativeKernelSession,
        display: NativeKernelMetalView,
        runIdentifier: UInt64
    ) {
        // The view can attach before the scene becomes active at launch.
        // A guest that hasn't started cannot acknowledge a suspend request.
        guard activity == .active, display.window != nil, runTask == nil,
              nativeKernelSession === session, status == .booting else { return }
        _ = session.setGPUHeld(false, immediately: true)
        runTask = Task.detached(priority: .userInitiated) { [weak self, session, display] in
            do {
                try Task.checkCancellation()
                // Keep the runtime's unretained Metal view alive until its run returns.
                let pointer = Unmanaged.passUnretained(display).toOpaque()
                let result = try session.run(metalView: pointer)
                await self?.nativeKernelDidFinish(runIdentifier: runIdentifier, result: result)
            } catch is CancellationError {
                return
            } catch {
                await self?.recordRunnerFailure(runIdentifier: runIdentifier,
                                               error: error.localizedDescription, traceTail: nil)
            }
        }
        status = .running
    }

    func setActivity(_ next: NativeKernelActivity) {
        guard activity.transition(to: next) else { return }
        if next == .background { runtime?.requestCacheSave() }
        guard let session = nativeKernelSession else { return }
        if status == .booting, let display = nativeKernelDisplay {
            startNativeKernelRunner(session, display: display, runIdentifier: runIdentifier)
            return
        }
        guard status == .running else { return }
        queueNativeLifecycleTransition(session, target: next, runIdentifier: runIdentifier)
    }

    private func queueNativeLifecycleTransition(
        _ session: NativeKernelSession,
        target: NativeKernelActivity,
        runIdentifier: UInt64
    ) {
        if target != .active {
            nativeKernelDisplay?.cancelActiveContacts()
            nativeKernelDisplay?.isPaused = true
        }
        let lease = target == .background ? NativeKernelBackgroundLease() : nil
        lease?.onExpiration = { [weak self, weak lease] in
            guard let lease else { return }
            guard let self else {
                lease.finish()
                return
            }
            self.expireNativeBackgroundLease(lease, session: session, runIdentifier: runIdentifier)
        }
        let previous = nativeLifecycleTask
        // Lifecycle operations can wait for guest console replies. Keep them off
        // the main actor and serialized, including across stop and the next boot.
        nativeLifecycleTask = Task.detached(priority: .userInitiated) { [weak self, session] in
            if let previous { await previous.value }
            let shouldApply = await self?.shouldApplyNativeLifecycle(
                session, target: target, runIdentifier: runIdentifier
            ) ?? false
            if shouldApply {
                var failure: String?
                _ = session.setGPUHeld(target != .active)
                switch target {
                case .active:
                    session.resume()
                case .inactive:
                    break
                case .background:
                    do {
                        let result = try session.quiesceResident()
                        if result.failedHostFlushCount > 0 || !result.storageConfirmed ||
                            (!result.guestSuspended && !result.guestAbsent) {
                            failure = "Native guest suspend was not fully confirmed (host flush failures \(result.failedHostFlushCount), storage \(result.guestStorage), suspension \(result.guestSuspension))."
                        }
                    } catch {
                        failure = "Native guest suspend failed: \(error)"
                    }
                }
                await self?.finishNativeLifecycle(session, target: target,
                                                 runIdentifier: runIdentifier, failure: failure)
            }
            await lease?.finish()
        }
    }

    private func expireNativeBackgroundLease(
        _ lease: NativeKernelBackgroundLease,
        session: NativeKernelSession,
        runIdentifier: UInt64
    ) {
        guard shouldApplyNativeLifecycle(session, target: .background, runIdentifier: runIdentifier) else {
            lease.finish()
            return
        }
        let previous = nativeEmergencyLifecycleTask
        // Kernarium's immediate hold explicitly interrupts a pending camera
        // wait. Normal holds/releases stay serialized on nativeLifecycleTask.
        nativeEmergencyLifecycleTask = Task.detached(priority: .userInitiated) { [weak self, session] in
            if let previous { await previous.value }
            _ = session.setGPUHeld(true, immediately: true)
            await self?.finishNativeBackgroundExpiration(session, runIdentifier: runIdentifier)
            await lease.finish()
        }
    }

    private func finishNativeBackgroundExpiration(_ session: NativeKernelSession, runIdentifier: UInt64) {
        guard self.runIdentifier == runIdentifier, nativeKernelSession === session else { return }
        if activity == .active {
            // A foreground edge may have overtaken the deadline's immediate
            // hold. Replay its release after that hold has completed.
            queueNativeLifecycleTransition(session, target: .active, runIdentifier: runIdentifier)
        }
    }

    private func shouldApplyNativeLifecycle(
        _ session: NativeKernelSession,
        target: NativeKernelActivity,
        runIdentifier: UInt64
    ) -> Bool {
        self.runIdentifier == runIdentifier && nativeKernelSession === session &&
            status == .running && activity == target
    }

    private func finishNativeLifecycle(
        _ session: NativeKernelSession,
        target: NativeKernelActivity,
        runIdentifier: UInt64,
        failure: String?
    ) {
        guard shouldApplyNativeLifecycle(session, target: target, runIdentifier: runIdentifier) else { return }
        if target == .active { nativeKernelDisplay?.isPaused = false }
        if let failure {
            lastError = failure
            nativeLifecycleNotice = failure
        } else if target != .active {
            nativeLifecycleNotice = nil
        }
    }

    private func nativeKernelDidFinish(runIdentifier: UInt64, result: Int32) {
        guard self.runIdentifier == runIdentifier else { return }
        lastStopReason = "Native UML runtime returned \(result)"
        status = result == 0 ? .stopped : .failed
        if result != 0 { lastError = lastStopReason }
        runTask = nil
    }

    func stop() {
        runIdentifier &+= 1

        let previousBootTask = bootTask
        let previousRunTask = runTask
        let previousDisplayTask = displayTask
        let previousRuntime = runtime
        let previousNativeSession = nativeKernelSession
        let previousNativeLifecycleTask = nativeLifecycleTask
        let previousNativeEmergencyTask = nativeEmergencyLifecycleTask
        nativeLifecycleTask = nil
        nativeEmergencyLifecycleTask = nil
        nativeKernelDisplay?.cancelActiveContacts()
        nativeKernelSession = nil
        nativeKernelDisplay = nil
        previousNativeSession?.requestStop()

        bootTask = nil
        runTask = nil
        displayTask = nil
        runtime = nil

        previousBootTask?.cancel()
        previousRunTask?.cancel()
        previousDisplayTask?.cancel()
        uartCoalescer?.cancel()
        uartCoalescer = nil

        scheduleCleanup(
            bootTask: previousBootTask,
            runTask: previousRunTask,
            displayTask: previousDisplayTask,
            runtime: previousRuntime,
            nativeLifecycleTask: previousNativeLifecycleTask,
            nativeEmergencyTask: previousNativeEmergencyTask
        )

        if status == .booting || status == .running {
            status = .stopped
        }
    }

    private func scheduleCleanup(
        bootTask: Task<Void, Never>?,
        runTask: Task<Void, Never>?,
        displayTask: Task<Void, Never>?,
        runtime: LinuxConsoleRuntime?,
        nativeLifecycleTask: Task<Void, Never>? = nil,
        nativeEmergencyTask: Task<Void, Never>? = nil
    ) {
        guard bootTask != nil || runTask != nil || displayTask != nil || runtime != nil || nativeLifecycleTask != nil || nativeEmergencyTask != nil else {
            return
        }

        cleanupIdentifier &+= 1
        let activeCleanupIdentifier = cleanupIdentifier
        let previousCleanupTask = cleanupTask

        cleanupTask = Task.detached(priority: .utility) { [weak self] in
            if let previousCleanupTask {
                await previousCleanupTask.value
            }
            if let bootTask {
                await bootTask.value
            }
            if let runTask {
                await runTask.value
            }
            if let displayTask {
                await displayTask.value
            }
            if let nativeLifecycleTask {
                await nativeLifecycleTask.value
            }
            if let nativeEmergencyTask {
                await nativeEmergencyTask.value
            }

            if let runtime {
                runtime.stopExecution()
                do {
                    try runtime.persistDiskImageIfNeeded()
                } catch {
                    await self?.recordPersistenceFailure(String(describing: error))
                }
            }

            await self?.cleanupDidFinish(identifier: activeCleanupIdentifier)
        }
    }

    private func waitForCleanupToFinish() async {
        while let cleanupTask {
            await cleanupTask.value
        }
    }

    private func cleanupDidFinish(identifier: UInt64) {
        guard identifier == cleanupIdentifier else {
            return
        }
        cleanupTask = nil
    }

    private func recordPersistenceFailure(_ error: String) {
        lastError = "failed to persist rootfs.ext4: \(error)"
    }

    func sendTerminalInput(_ input: String) {
        guard !input.isEmpty else {
            return
        }
        sendTerminalBytes(Array((input + "\n").utf8))
    }

    func sendTerminalBytes(_ bytes: [UInt8]) {
        guard !bytes.isEmpty else {
            return
        }
        if let nativeKernelSession {
            do {
                try nativeKernelSession.sendConsoleInput(Data(bytes))
            } catch {
                lastError = "Native console input failed: \(error)"
            }
            return
        }
        runtime?.queueInput(bytes)
    }

    func sendControlC() {
        sendTerminalBytes([0x03])
    }

    func sendTouch(_ event: TouchEvent) {
        runtime?.queueTouch(event)
    }

    func withDisplayFrameBytes(
        afterGeneration previousGeneration: UInt64?,
        _ body: (VirtualFramebufferFrameMetadata, UnsafeRawBufferPointer) -> Void
    ) -> VirtualFramebufferFrameMetadata? {
        runtime?.withDisplayFrameBytes(
            afterGeneration: previousGeneration,
            body
        )
    }

    func displayFrameLease(
        afterGeneration previousGeneration: UInt64?
    ) -> VirtualFramebufferFrameLease? {
        runtime?.displayFrameLease(afterGeneration: previousGeneration)
    }

    func recordDisplayPresented(
        generation: UInt64,
        uploadedBytes: Int,
        presentedAtNanoseconds: UInt64
    ) {
        runtime?.recordDisplayPresented(
            generation: generation,
            uploadedBytes: uploadedBytes,
            presentedAtNanoseconds: presentedAtNanoseconds
        )
    }

    func sendGuestKeyboardText(_ text: String) {
        if nativeKernelSession != nil {
            for event in LinuxKeyboardMapper.events(for: text) {
                nativeKernelSession?.sendKey(code: event.code, pressed: event.value != 0)
            }
            return
        }
        runtime?.queueKeyboardEvents(LinuxKeyboardMapper.events(for: text))
    }

    func sendGuestKey(code: UInt16) {
        if let nativeKernelSession {
            nativeKernelSession.sendKey(code: code, pressed: true)
            nativeKernelSession.sendKey(code: code, pressed: false)
            return
        }
        runtime?.queueKeyboardEvents([
            GuestKeyboardEvent(code: code, value: 1),
            GuestKeyboardEvent(code: code, value: 0)
        ])
    }

    private func startRunner(_ runtime: LinuxConsoleRuntime, runIdentifier: UInt64) {
        let bootRunSliceSteps = Self.bootRunSliceSteps
        let interactiveRunSliceSteps = Self.interactiveRunSliceSteps
        let idleRunSliceSteps = Self.idleRunSliceSteps
        let pendingInputRunSliceSteps = Self.pendingInputRunSliceSteps
        let bootProgressIntervalNanoseconds = Self.bootProgressIntervalNanoseconds
        let interactiveProgressIntervalNanoseconds = Self.interactiveProgressIntervalNanoseconds

        runTask = Task.detached(priority: .userInitiated) { [weak self, runtime] in
            var totalSteps = 0
            var lastProgressUpdate: UInt64 = 0
            let executionPacer = HostExecutionPacer()

            while !Task.isCancelled {
                var runDuration: UInt64 = 0
                do {
                    let sliceSteps = runtime.preferredRunSliceSteps(
                        bootSteps: bootRunSliceSteps,
                        interactiveSteps: interactiveRunSliceSteps,
                        idleSteps: idleRunSliceSteps,
                        pendingInputSteps: pendingInputRunSliceSteps
                    )
                    let sliceStart = DispatchTime.now().uptimeNanoseconds
                    let result = try runtime.runSlice(maxSteps: sliceSteps)
                    let sliceEnd = DispatchTime.now().uptimeNanoseconds
                    runDuration = sliceEnd &- sliceStart
                    totalSteps += result.steps
                    let stopReason = result.stopReason.description
                    let pc = runtime.pc

                    switch result.stopReason {
                    case .maxSteps, .yielded:
                        let now = DispatchTime.now().uptimeNanoseconds
                        let progressIntervalNanoseconds = runtime.hasSeenShellPrompt
                            ? interactiveProgressIntervalNanoseconds
                            : bootProgressIntervalNanoseconds

                        if lastProgressUpdate == 0 ||
                            now - lastProgressUpdate >= progressIntervalNanoseconds {
                            let counters = runtime.executionCounters()
                            await self?.recordRunnerProgress(
                                runIdentifier: runIdentifier,
                                steps: totalSteps,
                                nativeSteps: counters.native,
                                fallbackSteps: counters.fallback,
                                stopReason: stopReason,
                                pc: pc,
                                performance: runtime.performanceReport()
                            )
                            lastProgressUpdate = now
                        }

                    default:
                        let counters = runtime.executionCounters()
                        await self?.recordRunnerProgress(
                            runIdentifier: runIdentifier,
                            steps: totalSteps,
                            nativeSteps: counters.native,
                            fallbackSteps: counters.fallback,
                            stopReason: stopReason,
                            pc: pc,
                            performance: runtime.performanceReport()
                        )
                        await self?.recordRunnerStopped(runIdentifier: runIdentifier)

                        runtime.stopExecution()
                        do {
                            try runtime.persistDiskImageIfNeeded()
                        } catch {
                            await self?.recordPersistenceFailure(String(describing: error))
                        }

                        await self?.runnerTaskDidFinish(runIdentifier: runIdentifier)
                        return
                    }
                } catch {
                    let traceTail = runtime.traceTail()
                    await self?.recordRunnerFailure(
                        runIdentifier: runIdentifier,
                        error: String(describing: error),
                        traceTail: traceTail
                    )

                    runtime.stopExecution()
                    do {
                        try runtime.persistDiskImageIfNeeded()
                    } catch {
                        await self?.recordPersistenceFailure(String(describing: error))
                    }

                    await self?.runnerTaskDidFinish(runIdentifier: runIdentifier)
                    return
                }

                if runtime.shouldContinueInteractiveBurst {
                    continue
                } else if let generation = runtime.hostIdleWaitGeneration {
                    await runtime.waitForHostActivity(after: generation)
                } else if let generation = runtime.continuousExecutionPacingGeneration {
                    let now = DispatchTime.now().uptimeNanoseconds
                    let delay = executionPacer.delayNanoseconds(
                        afterRunDuration: runDuration,
                        nowNanoseconds: now,
                        latestInteractionNanoseconds: runtime.latestHostActivityNanoseconds
                    )
                    if delay > 0 {
                        await runtime.waitForContinuousExecutionPacing(
                            after: generation, timeoutNanoseconds: delay
                        )
                    } else {
                        await Task.yield()
                    }
                } else {
                    await Task.yield()
                }
            }

            await self?.runnerTaskDidFinish(runIdentifier: runIdentifier)
        }
    }

    private func startDisplayPublisher(
        _ runtime: LinuxConsoleRuntime,
        runIdentifier: UInt64
    ) {
        displayTask = Task.detached(priority: .userInitiated) { [weak self, runtime] in
            var publishedGeneration: UInt64?

            while !Task.isCancelled {
                let commit = runtime.displayCommitSnapshot
                if commit.generation == publishedGeneration {
                    await runtime.waitForDisplayCommit(after: commit.generation)
                    continue
                }

                // Publish metadata only. The surface refresh owns pixel pacing;
                // awaiting the main-actor receipt bounds outstanding notifications.
                guard let metadata = runtime.displayFrameMetadata(
                    afterGeneration: publishedGeneration
                ) else {
                    await runtime.waitForDisplayCommit(after: commit.generation)
                    continue
                }
                let publishedAt = DispatchTime.now().uptimeNanoseconds
                runtime.recordDisplayPublished(
                    metadata,
                    publishedAtNanoseconds: publishedAt
                )
                publishedGeneration = metadata.generation
                await self?.recordDisplayMetadata(
                    runIdentifier: runIdentifier,
                    metadata: metadata
                )
            }
        }
    }

    private func recordDisplayMetadata(
        runIdentifier: UInt64,
        metadata: VirtualFramebufferFrameMetadata
    ) {
        guard runIdentifier == self.runIdentifier else { return }
        displayFeed.publish(metadata)
    }

    private func recordRunnerProgress(
        runIdentifier: UInt64,
        steps: Int,
        nativeSteps: Int,
        fallbackSteps: Int,
        stopReason: String,
        pc: UInt64,
        performance: String
    ) {
        guard runIdentifier == self.runIdentifier else {
            return
        }
        lastStopReason = "\(stopReason) pc=\(Self.hex(pc))"
        performanceFeed.update(
            steps: steps,
            nativeSteps: nativeSteps,
            fallbackSteps: fallbackSteps,
            summary: performance
        )
        writePerformanceSnapshot(
            steps: steps,
            stopReason: stopReason,
            performance: performance
        )
    }

    private func recordRunnerStopped(runIdentifier: UInt64) {
        guard runIdentifier == self.runIdentifier else {
            return
        }
        writeLastStopReport(reason: lastStopReason ?? "backend stopped",
                            traceTail: runtime?.traceTail())
        displayTask?.cancel()
        displayTask = nil
        runtime = nil
        status = .stopped
        bootTask = nil
    }

    private func recordRunnerFailure(runIdentifier: UInt64, error: String, traceTail: String?) {
        guard runIdentifier == self.runIdentifier else {
            return
        }
        writePerformanceFailure(error: error, traceTail: traceTail)
        displayTask?.cancel()
        displayTask = nil
        runtime = nil
        lastError = [error, traceTail].compactMap { $0 }.joined(separator: "\n")
        status = .failed
        bootTask = nil
    }

    private func runnerTaskDidFinish(runIdentifier: UInt64) {
        guard runIdentifier == self.runIdentifier else {
            return
        }
        runTask = nil
    }

    private func finishBootPreparation(
        runtime: LinuxConsoleRuntime,
        linuxReport: LinuxHostReport,
        runIdentifier: UInt64
    ) {
        guard runIdentifier == self.runIdentifier else {
            return
        }
        bootTask = nil
        self.runtime = runtime
        displayFeed.metalFrameSource = runtime.metalFrameSource
        self.linuxReport = linuxReport
        performanceFeed.reset()
        status = .running
        startRunner(runtime, runIdentifier: runIdentifier)
        startDisplayPublisher(runtime, runIdentifier: runIdentifier)
    }

    private func recordBootFailure(runIdentifier: UInt64, error: String) {
        guard runIdentifier == self.runIdentifier else {
            return
        }
        bootTask = nil
        lastError = error
        status = .failed
    }

    private func appendUART(_ bytes: [UInt8], runIdentifier: UInt64) {
        guard runIdentifier == self.runIdentifier else {
            return
        }
        guard !bytes.isEmpty else {
            return
        }

        var text = terminal.text
        text += String(decoding: consumeTerminalControlQueries(bytes), as: UTF8.self)
        appendFilesystemLoadingMessageIfNeeded(to: &text)
        if text.utf8.count > Self.terminalLimit {
            text = String(text.suffix(Self.terminalLimit))
        }
        terminal.text = text
#if targetEnvironment(simulator)
        appendSimulatorUARTLog(bytes)
#endif
        launchPhoshIfNeeded()
        if !isPhoshReady, runtime?.hasInteractiveWorkloadReady == true {
            isPhoshReady = true
        }
    }

    private func consumeTerminalControlQueries(_ bytes: [UInt8]) -> [UInt8] {
        var visible = [UInt8]()
        visible.reserveCapacity(bytes.count)

        for byte in bytes {
            if pendingTerminalControlBytes.isEmpty {
                if byte == Self.cursorPositionQuery[0] {
                    pendingTerminalControlBytes.append(byte)
                } else {
                    visible.append(byte)
                }
                continue
            }

            if byte == Self.cursorPositionQuery[pendingTerminalControlBytes.count] {
                pendingTerminalControlBytes.append(byte)
                if pendingTerminalControlBytes.count == Self.cursorPositionQuery.count {
                    pendingTerminalControlBytes.removeAll(keepingCapacity: true)
                    sendTerminalBytes(Self.cursorPositionReply)
                }
                continue
            }

            visible.append(contentsOf: pendingTerminalControlBytes)
            pendingTerminalControlBytes.removeAll(keepingCapacity: true)
            if byte == Self.cursorPositionQuery[0] {
                pendingTerminalControlBytes.append(byte)
            } else {
                visible.append(byte)
            }
        }

        return visible
    }

#if targetEnvironment(simulator)
    private static var simulatorUARTLogURL: URL? {
        // Bound local diagnostics even during long Simulator sessions.
        guard let cachesURL = FileManager.default.urls(
                for: .cachesDirectory,
                in: .userDomainMask
              ).first else {
            return nil
        }
        return cachesURL.appendingPathComponent("pinecone-uart.log")
    }

    private func appendSimulatorUARTLog(_ bytes: [UInt8]) {
        guard let uartLogURL = Self.simulatorUARTLogURL else {
            return
        }
        if !FileManager.default.fileExists(atPath: uartLogURL.path) {
            FileManager.default.createFile(atPath: uartLogURL.path, contents: nil)
        }
        guard let handle = try? FileHandle(forWritingTo: uartLogURL) else {
            return
        }
        defer { try? handle.close() }
        do {
            if try handle.seekToEnd() >= 4 * 1024 * 1024 {
                try handle.truncate(atOffset: 0)
            }
            try handle.write(contentsOf: Data(bytes))
        } catch {
            return
        }
    }
#endif

    private static var performanceLogURL: URL? {
        guard let cachesURL = FileManager.default.urls(
                for: .cachesDirectory,
                in: .userDomainMask
              ).first else {
            return nil
        }
        return cachesURL.appendingPathComponent("pinecone-performance.log")
    }

    private func writePerformanceSnapshot(
        steps: Int,
        stopReason: String,
        performance: String
    ) {
        guard let performanceLogURL = Self.performanceLogURL else { return }
        let snapshot = "steps=\(steps) stop=\(stopReason)\n\(performance)\n"
        try? Data(snapshot.utf8).write(to: performanceLogURL, options: .atomic)
    }

    private func writePerformanceFailure(error: String, traceTail: String?) {
        writeLastStopReport(reason: error, traceTail: traceTail)
        guard let performanceLogURL = Self.performanceLogURL else { return }
        var snapshot = "runner-failure=\(error)\n"
        if let traceTail, !traceTail.isEmpty {
            snapshot += "trace-tail:\n\(traceTail)\n"
        }
        try? Data(snapshot.utf8).write(to: performanceLogURL, options: .atomic)
    }

    private func writeLastStopReport(reason: String, traceTail: String?) {
        guard let caches = FileManager.default.urls(for: .cachesDirectory,
                                                     in: .userDomainMask).first else { return }
        let report: [String: String] = [
            "timestamp": ISO8601DateFormatter().string(from: Date()),
            "reason": reason,
            "traceTail": traceTail ?? "",
        ]
        guard let data = try? JSONSerialization.data(withJSONObject: report,
                                                     options: [.sortedKeys]) else { return }
        try? data.write(to: caches.appendingPathComponent("pinecone-last-stop.json"),
                        options: .atomic)
    }

#if targetEnvironment(simulator)
    nonisolated static let simulatorApplicationCommand = ProcessInfo.processInfo.environment[
        "PINECONE_SIMULATOR_POST_READY_COMMAND"
    ].flatMap { $0.isEmpty ? nil : $0 }
#endif

    private func launchPhoshIfNeeded() {
        guard !phoshLaunchCommandSent, hasShellPrompt else {
            return
        }
        phoshLaunchCommandSent = true
        runtime?.beginInteractiveWorkloadProfile()
        // Older Alpine disks read these defaults before starting Phosh.
        let command = "PINECONE_INTERACTION_TRACE=1 PINECONE_PIXMAN_DIAGNOSTICS=1 " +
            "PINECONE_PHOC_ANIMATIONS=1 PINECONE_SETTINGS_PREWARM=1 " +
            "PINECONE_WLROOTS_SHM_SNAPSHOT=1 PINECONE_WLROOTS_DMABUF=1 start-pinecone-phosh"
#if targetEnvironment(simulator)
        // A scripted application launch needs the shell after Phosh starts.
        sendTerminalInput(Self.simulatorApplicationCommand == nil ? command : command + " &")
#else
        sendTerminalInput(command)
#endif
    }

    private func appendFilesystemLoadingMessageIfNeeded(to terminalText: inout String) {
        guard runtime != nil, !filesystemLoadingMessagePrinted,
              status == .running,
              !hasShellPrompt,
              terminalText.contains("legacy bootconsole [pl11] disabled") else {
            return
        }
        let filesystemMessages = [
            "arm64viz init: mounting persistent root",
            "arm64viz init: switching to persistent root",
            "arm64viz rootfs:",
            "arm64viz-root"
        ]
        guard !filesystemMessages.contains(where: terminalText.contains) else {
            return
        }
        if !terminalText.hasSuffix("\n") {
            terminalText += "\n"
        }
        terminalText += "loading filesystem...\n"
        filesystemLoadingMessagePrinted = true
    }

    nonisolated private static func loadBundledAlpineArtifacts() throws -> BootArtifactBundle {
        guard let kernelURL = Bundle.main.url(forResource: "Image", withExtension: nil) else {
            throw VMError.deviceError("bundled Linux Image resource is missing")
        }

        let initrdNames = [
            "initramfs-minimal-ttyinit.cpio",
            "initramfs-virt-ttyinit.cpio",
            "initramfs-virt-repacked-console.cpio",
            "initramfs-virt"
        ]
        let initrdCandidate = initrdNames.lazy.compactMap { name -> (String, URL)? in
            Bundle.main.url(forResource: name, withExtension: nil).map { (name, $0) }
        }.first
        guard let (initrdName, initrdURL) = initrdCandidate else {
            throw VMError.deviceError("bundled Linux initramfs resource is missing")
        }

        let kernel = try Data(contentsOf: kernelURL, options: .mappedIfSafe)
        let initrd = try Data(contentsOf: initrdURL, options: .mappedIfSafe)
        let disk = try loadWritableDiskImage()
        return BootArtifactBundle(
            artifacts: LinuxBootArtifacts(
                kernelImage: [UInt8](kernel),
                initrd: [UInt8](initrd),
                diskByteCountHint: disk?.byteCount
            ),
            kernelResourceName: "Image",
            initrdResourceName: initrdName,
            diskResourceName: disk == nil ? nil : "rootfs.ext4",
            diskPersistenceURL: disk?.url,
            bootArguments: linuxConsoleBootArguments()
        )
    }

    nonisolated private static func loadWritableDiskImage() throws -> (url: URL, byteCount: Int)? {
        guard let bundledDiskURL = Bundle.main.url(forResource: "rootfs", withExtension: "ext4") else {
            return nil
        }

        let bundledFingerprint = try diskFingerprint(forResourceAt: bundledDiskURL)
        let fileManager = FileManager.default
        let supportRoot = try fileManager.url(
            for: .applicationSupportDirectory,
            in: .userDomainMask,
            appropriateFor: nil,
            create: true
        )
        let diskDirectory = supportRoot.appendingPathComponent("Pinecone", isDirectory: true)
        try fileManager.createDirectory(at: diskDirectory, withIntermediateDirectories: true)

        let writableDiskURL = diskDirectory.appendingPathComponent("rootfs.ext4")
        let fingerprintURL = diskDirectory.appendingPathComponent("rootfs.bundle-fingerprint")
        let storedFingerprint = (try? String(contentsOf: fingerprintURL, encoding: .utf8))?
            .trimmingCharacters(in: .whitespacesAndNewlines)

        if !fileManager.fileExists(atPath: writableDiskURL.path) ||
            storedFingerprint != bundledFingerprint {
            let backupURL = diskDirectory.appendingPathComponent("rootfs.previous.ext4")
            try? fileManager.removeItem(at: backupURL)

            let stagingURL = diskDirectory.appendingPathComponent("rootfs.staging.ext4")
            try? fileManager.removeItem(at: stagingURL)
            try cloneOrCopyDiskImage(
                from: bundledDiskURL,
                to: stagingURL,
                fileManager: fileManager
            )

            if fileManager.fileExists(atPath: writableDiskURL.path) {
                _ = try fileManager.replaceItemAt(
                    writableDiskURL,
                    withItemAt: stagingURL,
                    backupItemName: "rootfs.previous.ext4",
                    options: .withoutDeletingBackupItem
                )
            } else {
                try fileManager.moveItem(at: stagingURL, to: writableDiskURL)
            }
            try bundledFingerprint.write(to: fingerprintURL, atomically: true, encoding: .utf8)
        }

        let attributes = try fileManager.attributesOfItem(atPath: writableDiskURL.path)
        let byteCount = (attributes[.size] as? NSNumber)?.intValue ?? 0
        guard byteCount > 0 else {
            throw VMError.deviceError("persistent rootfs image is empty")
        }
        return (writableDiskURL, byteCount)
    }

    nonisolated private static func diskFingerprint(forResourceAt url: URL) throws -> String {
        if let identityURL = Bundle.main.url(
            forResource: "rootfs.ext4",
            withExtension: "sha256"
        ),
        let identity = try? String(contentsOf: identityURL, encoding: .utf8)
            .trimmingCharacters(in: .whitespacesAndNewlines),
        !identity.isEmpty {
            return identity
        }

        let attributes = try FileManager.default.attributesOfItem(atPath: url.path)
        let byteCount = (attributes[.size] as? NSNumber)?.uint64Value ?? 0
        return "size-\(byteCount)"
    }

    nonisolated private static func cloneOrCopyDiskImage(
        from sourceURL: URL,
        to destinationURL: URL,
        fileManager: FileManager
    ) throws {
        let cloneResult: Int32 = sourceURL.withUnsafeFileSystemRepresentation { sourcePath in
            destinationURL.withUnsafeFileSystemRepresentation { destinationPath in
                guard let sourcePath, let destinationPath else {
                    errno = EINVAL
                    return -1
                }
                return clonefile(sourcePath, destinationPath, 0)
            }
        }
        if cloneResult == 0 {
            return
        }

        let cloneError = errno
        do {
            try fileManager.copyItem(at: sourceURL, to: destinationURL)
        } catch {
            throw VMError.deviceError(
                "failed to provision persistent rootfs (clone errno \(cloneError)): \(error)"
            )
        }
    }

    nonisolated private static func makeLinuxReport(
        from result: LinuxBootLoadResult,
        bundle: BootArtifactBundle,
        backendName: String
    ) -> LinuxHostReport {
        let artifacts = bundle.artifacts
        let diskDescription: String
        if let diskResourceName = bundle.diskResourceName {
            diskDescription = "\(diskResourceName) attached as the system disk (\(byteCount(artifacts.diskByteCountHint ?? 0)))"
        } else {
            diskDescription = "rootfs.ext4 not bundled"
        }
        return LinuxHostReport(
            guest: result.configuration.machineName,
            profile: result.layout.profile.rawValue,
            backend: backendName,
            shellTarget: "persistent rootfs /sbin/init with ttyAMA0 shell",
            kernelArtifact: "Bundle resource: \(bundle.kernelResourceName) (\(byteCount(artifacts.kernelImage.count)))",
            initrdArtifact: "Bundle resource: \(bundle.initrdResourceName) (\(byteCount(artifacts.initrd?.count ?? 0))) • \(diskDescription)",
            entryPoint: hex(result.layout.kernelLoadAddress),
            fdtAddress: hex(result.layout.fdtLoadAddress),
            fdtByteCount: result.layout.fdtByteCount,
            bootArguments: result.layout.bootArguments,
            traceBlocker: "guest outbound networking now uses the host TCP/UDP stack plus ICMP echo bridging; broader slirp-style parity is still incomplete",
            canExecuteNow: true,
            nextBackendWork: [
                "Broaden ICMP/error handling and make UDP NAT fully stateful",
                "Implement virtio-input event queues and map iOS touch coordinates",
                "Replace simplefb bring-up with DRM/KMS scanout for Wayland guests",
                "Keep rootfs writeback policy explicit for persistent guest images",
                "Move guest images into a signed internal asset manifest"
            ]
        )
    }

    nonisolated private static func hex(_ value: UInt64) -> String {
        "0x" + String(value, radix: 16)
    }

    nonisolated private static func byteCount(_ count: Int) -> String {
        let mib = Double(count) / 1_048_576
        return String(format: "%.1f MiB", mib)
    }
}

private struct BootArtifactBundle {
    let artifacts: LinuxBootArtifacts
    let kernelResourceName: String
    let initrdResourceName: String
    let diskResourceName: String?
    let diskPersistenceURL: URL?
    let bootArguments: String
}

private struct GuestKeyboardEvent {
    let code: UInt16
    let value: Int32
}

private enum LinuxKeyboardMapper {
    private static let keyCodes: [Character: UInt16] = [
        "1": 2, "2": 3, "3": 4, "4": 5, "5": 6, "6": 7, "7": 8, "8": 9, "9": 10, "0": 11,
        "-": 12, "=": 13, "q": 16, "w": 17, "e": 18, "r": 19, "t": 20, "y": 21, "u": 22,
        "i": 23, "o": 24, "p": 25, "[": 26, "]": 27, "a": 30, "s": 31, "d": 32, "f": 33,
        "g": 34, "h": 35, "j": 36, "k": 37, "l": 38, ";": 39, "'": 40, "`": 41, "\\": 43,
        "z": 44, "x": 45, "c": 46, "v": 47, "b": 48, "n": 49, "m": 50, ",": 51, ".": 52,
        "/": 53, " ": 57
    ]
    private static let shifted: [Character: Character] = [
        "!": "1", "@": "2", "#": "3", "$": "4", "%": "5", "^": "6", "&": "7", "*": "8",
        "(": "9", ")": "0", "_": "-", "+": "=", "{": "[", "}": "]", ":": ";", "\"": "'",
        "~": "`", "|": "\\", "<": ",", ">": ".", "?": "/"
    ]

    static func events(for text: String) -> [GuestKeyboardEvent] {
        text.flatMap(events(for:))
    }

    private static func events(for character: Character) -> [GuestKeyboardEvent] {
        if character == "\n" || character == "\r" { return tap(28) }
        if character == "\t" { return tap(15) }

        var base = character
        var needsShift = false
        if let shiftedBase = shifted[character] {
            base = shiftedBase
            needsShift = true
        } else if character.isUppercase {
            base = Character(String(character).lowercased())
            needsShift = true
        }
        guard let code = keyCodes[base] else { return [] }
        if needsShift {
            return [
                GuestKeyboardEvent(code: 42, value: 1),
                GuestKeyboardEvent(code: code, value: 1),
                GuestKeyboardEvent(code: code, value: 0),
                GuestKeyboardEvent(code: 42, value: 0)
            ]
        }
        return tap(code)
    }

    private static func tap(_ code: UInt16) -> [GuestKeyboardEvent] {
        [GuestKeyboardEvent(code: code, value: 1), GuestKeyboardEvent(code: code, value: 0)]
    }
}

private final class LinuxConsoleRuntime: @unchecked Sendable {
    private static let networkPumpRunSliceSteps = 2_000
    private static let bootChunkRunSliceSteps = 40_000
    private static let interactiveChunkRunSliceSteps = 1_000_000
    private static let pendingInputChunkRunSliceSteps = 80_000
    private static let touchDeliveryChunkRunSliceSteps = 131_072
    private static let touchTrackingChunkRunSliceSteps = 1_048_576
    private static let touchRenderingChunkRunSliceSteps = 2_097_152
    private static let applicationLaunchChunkRunSliceSteps = 2_000_000
    private static let normalSecondaryRunSliceSteps = 262_144
    private static let touchDeliverySecondaryRunSliceSteps = 524_288
    private static let touchTrackingSecondaryRunSliceSteps = 1_048_576
    private static let touchRenderingSecondaryRunSliceSteps = 2_097_152
    private static let applicationLaunchSecondaryRunSliceSteps = 1_048_576
    private static let normalWallClockRunBudgetNanoseconds: UInt64 = 20_000_000
    private static let touchDeliveryWallClockRunBudgetNanoseconds: UInt64 = 4_000_000
    private static let touchTrackingWallClockRunBudgetNanoseconds: UInt64 = 10_000_000
    private static let touchRenderingWallClockRunBudgetNanoseconds: UInt64 = 16_000_000
    private static let applicationLaunchWallClockRunBudgetNanoseconds: UInt64 = 12_000_000
    private static let maximumIdleTimerWaitNanoseconds: UInt64 = 250_000_000
    private static let maximumPendingInputBytes = 64 * 1024
    private static let maximumPendingTouchEvents = 256
    private static let maximumPendingKeyboardEvents = 4_096
    private static func virtualCPUCount(for profile: LinuxGuestProfile) -> Int {
        let environment = ProcessInfo.processInfo.environment
        let requested = environment["PINECONE_VCPU_COUNT"].flatMap(Int.init)
        return min(max(requested ?? profile.recommendedVirtualCPUCount, 1), 8)
    }
#if targetEnvironment(simulator)
    private static let defaultGuestMemoryMiB = 1024
    private static let maximumGuestMemoryMiB = 2048
#else
    private static let defaultGuestMemoryMiB = 384
    private static let maximumGuestMemoryMiB = 1024
#endif

    private static func guestMemorySize() -> Int {
        let requestedMiB = ProcessInfo.processInfo.environment["PINECONE_GUEST_MEMORY_MB"]
            .flatMap(Int.init)
        let memoryMiB = min(max(requestedMiB ?? defaultGuestMemoryMiB, 128), maximumGuestMemoryMiB)
        return memoryMiB * 1024 * 1024
    }

    let loadResult: LinuxBootLoadResult
    let backendName: String
    let diskPersistenceURL: URL?

    private let machine: ResearchMachine
    let metalFrameSource: GuestMetalFrameSource?
    private let graphicsAccelerator: PineconeMetalGraphicsAccelerator?
    private let networkBridge: LinkLocalVirtIONetworkBackend
    private let hostWakeSignal: HostWakeSignal
    private let inputPreemptionSignal: HostPreemptionSignal
    private let displayCommitSignal: DisplayCommitSignal
    private let performanceTimeline = VMPerformanceTimeline()
    private let uartOutputBuffer: LockedByteBuffer
    private let onUART: @Sendable ([UInt8]) -> Void
    private let lock = NSLock()
    private let persistenceLock = NSLock()
    private var pendingInput: [UInt8] = []
    private var pendingInputReadIndex = 0
    private var pendingTouches = TouchMotionQueue(
        capacity: maximumPendingTouchEvents,
        maximumPendingMotionSamplesPerGesture: 2
    )
    private var queuedTouchEventCount = 0
    private var drainedTouchEventCount = 0
    private var droppedTouchEventCount = 0
    private var primaryPacingWaitCount: UInt64 = 0
    private var primaryPacingRequestedNanoseconds: UInt64 = 0
    private var primaryPacingElapsedNanoseconds: UInt64 = 0
    private var primaryPacingMaximumNanoseconds: UInt64 = 0
    private var primaryPacingGenerationChanges: UInt64 = 0
    private var pendingKeyboardEvents: [GuestKeyboardEvent] = []
    private var diskPersistenceCompleted = false
    private var stopRequested = false
    private var pendingInputTimestamp: UInt64?
    private var lastInputLatencyNanoseconds: UInt64?
    private var lastHostActivityNanoseconds: UInt64?
    private var touchInteractionActive = false
    private var interactionExecutionPolicy = InteractionExecutionPolicy()
    private var touchSchedulingDeliveryTargetFrameCount = 0
    // A scheduling hint only; display progress does not establish input causality.
    private var touchBurstBaselineDisplayGeneration: UInt64 = 0
    private enum ExecutionProfile: UInt8 {
        case normal
        case touchDelivery
        case touchTracking
        case touchRendering
        case applicationLaunch
    }

    private var executionProfile = ExecutionProfile.normal
    private var touchDeliverySlicePending = false
    private let metricsQueue = DispatchQueue(label: "me.gmoran.pinecone.metrics", qos: .utility)
    private var metricsPending = false
    private var wrotePresentedFrameMetrics = false
    private var shellPromptSeen = false
    private var lastRunSliceObservedWFI = false
    private var displayContentVisible = false
    private var displayBlankedAfterShell = false
    private var interactiveWorkloadReady = false
    private var applicationExecutionPolicy = ApplicationExecutionPolicy()
    private var guestTraceDecoder = GuestGraphicsTraceDecoder()
    private var guestControlConsoleFilter = GuestControlConsoleFilter()
    private var latestHotPCProfile: [[String: String]] = []
    private var cacheSavePending = false
    private var hotPCResetPending = false
    private var uartPromptTail = ""
#if targetEnvironment(simulator)
    private var lastFramebufferDumpNanoseconds: UInt64 = 0
#endif

    init(
        artifacts: LinuxBootArtifacts,
        diskPersistenceURL: URL?,
        bootArguments: String,
        onUART: @escaping @Sendable ([UInt8]) -> Void
    ) throws {
        let profile = LinuxGuestProfile.generic
        let uartOutputBuffer = LockedByteBuffer()
        let fileBackedStorage = try diskPersistenceURL.map(FileBackedVirtIOBlockStorage.init(url:))
        let virtualCPUCount = Self.virtualCPUCount(for: profile)
        let diskByteCount = fileBackedStorage?.count ?? artifacts.diskImage?.count ?? 0
        let machine = try MachineFactory.makeResearchMachine(
            memorySize: Self.guestMemorySize(),
            blockStorageSize: max(1024 * 1024, diskByteCount),
            blockStorage: fileBackedStorage,
            virtualCPUCount: virtualCPUCount,
            scheduling: .applicationDefault,
            parallelCounterTicksPerHostSecond:
                profile.recommendedCounterTicksPerHostSecond,
            parallelActiveCounterTicksPerHostSecond:
                profile.recommendedSMPActiveCounterTicksPerHostSecond,
            virtioTransport: .mmio,
            publishedDevices: diskByteCount == 0 ? .linuxConsole : .full
        )
        let networkBridge = LinkLocalVirtIONetworkBackend()
        let graphicsAccelerator = PineconeMetalGraphicsAccelerator()
        let hostWakeSignal = HostWakeSignal()
        let inputPreemptionSignal = HostPreemptionSignal()
        let displayCommitSignal = DisplayCommitSignal()
        machine.parallelVCPUCluster?.setHostWakeHandler { [weak hostWakeSignal] in
            hostWakeSignal?.signal()
        }
        machine.virtioNetwork.attachNetworkBackend(networkBridge)
        let display = machine.virtioDisplay
        display.attachGraphicsAccelerator(graphicsAccelerator)
        // Only a VirGL renderer can produce GPU-resident scanouts. Keep the
        // bundled 2D guest on its shared framebuffer without an extra lock per frame.
        if display.displayPerformanceCounters["virglEnabled"] == 1,
           let device = MTLCreateSystemDefaultDevice() {
            display.enableMetalScanout(device: device)
            metalFrameSource = { [weak display] generation in
                display?.displayMetalFrame(afterGeneration: generation)
            }
        } else {
            metalFrameSource = nil
        }
        networkBridge.onFramesAvailable = { [weak networkDevice = machine.virtioNetwork, weak hostWakeSignal] in
            networkDevice?.pumpNetworkReceiveQueue()
            hostWakeSignal?.signal()
        }
        machine.virtioDisplay.onDisplayFrameCommitted = { [weak displayCommitSignal, weak hostWakeSignal] generation in
            displayCommitSignal?.note(generation: generation)
            hostWakeSignal?.signal()
        }
        let result = try LinuxDirectBootAdapter(
            artifacts: artifacts,
            profile: profile,
            bootArguments: bootArguments
        ).loadWithResult(into: machine.vm)
        machine.vm.memory.beginConcurrentExecution()

        machine.vm.timerCyclesPerInstruction = 1
        machine.vm.wallClockRunBudgetNanoseconds =
            Self.normalWallClockRunBudgetNanoseconds
        machine.vm.nativeCheckpointBlockInterval = 4_096
        machine.vm.hostPreemptionGenerationProvider = inputPreemptionSignal.makeGenerationProvider()
        if let backend = machine.vm.backend as? SoftwareARM64Backend {
            backend.fallbackInterpreterPolicy = .nativeOnly
        }
        machine.parallelVCPUCluster?.configureExecution(
            timerCyclesPerInstruction: machine.vm.timerCyclesPerInstruction,
            wallClockRunBudgetNanoseconds: machine.vm.wallClockRunBudgetNanoseconds,
            nativeCheckpointBlockInterval: machine.vm.nativeCheckpointBlockInterval,
            hostPreemptionGenerationProvider: machine.vm.hostPreemptionGenerationProvider,
            fallbackInterpreterPolicy: .nativeOnly
        )
        machine.vm.exceptionStormThreshold = 0
        machine.vm.systemRegisterTraceCapacity = 0
        machine.vm.systemRegisterReadTraceCapacity = 0
        machine.vm.disableInstructionTrace()
        machine.vm.enableMMIOTrace(capacity: 0)
        machine.uart.onByte = { byte in
            uartOutputBuffer.append(byte)
        }

        self.machine = machine
        self.graphicsAccelerator = graphicsAccelerator
        self.networkBridge = networkBridge
        self.hostWakeSignal = hostWakeSignal
        self.inputPreemptionSignal = inputPreemptionSignal
        self.displayCommitSignal = displayCommitSignal
        self.uartOutputBuffer = uartOutputBuffer
        self.onUART = onUART
        self.loadResult = result
        self.backendName = machine.vm.backend.name
        self.diskPersistenceURL = diskPersistenceURL
    }

    deinit {
        stopExecution()
    }

    func requestCacheSave() {
        lock.lock()
        cacheSavePending = true
        lock.unlock()
        machine.parallelVCPUCluster?.requestSecondaryCacheSave()
        hostWakeSignal.signal()
    }

    func stopExecution() {
        lock.lock()
        guard !stopRequested else { lock.unlock(); return }
        stopRequested = true
        applicationExecutionPolicy.cancelAll()
        lock.unlock()
        machine.parallelVCPUCluster?.stop()
        (machine.vm.backend as? SoftwareARM64Backend)?.saveACECache()
    }

    var pc: UInt64 {
        machine.vm.cpu.pc
    }

    func queueInput(_ bytes: [UInt8]) {
        guard !bytes.isEmpty else {
            return
        }

        lock.lock()
        compactPendingInputLockedIfNeeded(force: false)

        let pendingCount = pendingInput.count - pendingInputReadIndex
        let availableCapacity = max(0, Self.maximumPendingInputBytes - pendingCount)
        let appendedInput: Bool
        if availableCapacity > 0 {
            pendingInput.append(contentsOf: bytes.prefix(availableCapacity))
            let now = DispatchTime.now().uptimeNanoseconds
            pendingInputTimestamp = now
            lastHostActivityNanoseconds = now
            appendedInput = true
        } else {
            appendedInput = false
        }
        lock.unlock()
        if appendedInput {
            inputPreemptionSignal.signal()
            hostWakeSignal.signal()
        }
    }

    func queueTouch(_ event: TouchEvent) {
        lock.lock()
        let now = DispatchTime.now().uptimeNanoseconds
        let identity = performanceTimeline.beginInputTrace(event, queuedAt: now)
        let tracedEvent = TouchEvent(x: event.x, y: event.y, isDown: event.isDown,
            timestampNanoseconds: event.timestampNanoseconds, phase: event.phase, traceIdentity: identity)
        let accepted = pendingTouches.enqueue(tracedEvent, nowNanoseconds: now)
        for disposition in pendingTouches.drainTraceDispositions() {
            performanceTimeline.recordInputDisposition(disposition.identity,
                reason: disposition.reason, atNanoseconds: now)
        }
        droppedTouchEventCount = pendingTouches.discardedMotionCount + pendingTouches.rejectedGestureCount

        guard accepted else {
            lock.unlock()
            return
        }

        queuedTouchEventCount += 1
        lastHostActivityNanoseconds = now
        touchInteractionActive = event.isDown
        interactionExecutionPolicy.input(at: now, isDown: event.isDown)

        lock.unlock()
        inputPreemptionSignal.signal()
        machine.parallelVCPUCluster?.signal()
        hostWakeSignal.signal()
    }

    func queueKeyboardEvents(_ events: [GuestKeyboardEvent]) {
        guard !events.isEmpty else {
            return
        }

        lock.lock()
        let overflow = pendingKeyboardEvents.count + events.count - Self.maximumPendingKeyboardEvents
        if overflow > 0 {
            pendingKeyboardEvents.removeFirst(min(overflow, pendingKeyboardEvents.count))
        }
        pendingKeyboardEvents.append(contentsOf: events.suffix(Self.maximumPendingKeyboardEvents))
        lastHostActivityNanoseconds = DispatchTime.now().uptimeNanoseconds
        lock.unlock()
        inputPreemptionSignal.signal()
        machine.parallelVCPUCluster?.signal()
        hostWakeSignal.signal()
    }

    var hasPendingInput: Bool {
        lock.lock()
        let result = pendingInputReadIndex < pendingInput.count ||
            !pendingTouches.isEmpty ||
            !pendingKeyboardEvents.isEmpty
        lock.unlock()
        return result
    }

    var hasSeenShellPrompt: Bool {
        lock.lock()
        let result = shellPromptSeen
        lock.unlock()
        return result
    }

    var hasInteractiveWorkloadReady: Bool {
        lock.lock()
        let result = interactiveWorkloadReady
        lock.unlock()
        return result
    }

    var latestHostActivityNanoseconds: UInt64? {
        lock.lock()
        let value = lastHostActivityNanoseconds
        lock.unlock()
        return value
    }

    private var hasLatencySensitiveTouch: Bool {
        lock.lock()
        let result = isTouchLatencySensitiveLocked(
            now: DispatchTime.now().uptimeNanoseconds
        )
        lock.unlock()
        return result
    }

    private var hasLatencySensitiveApplicationLaunch: Bool {
        lock.lock()
        let result = isApplicationLaunchLatencySensitiveLocked(
            now: DispatchTime.now().uptimeNanoseconds
        )
        lock.unlock()
        return result
    }

    private func isApplicationLaunchLatencySensitiveLocked(now: UInt64) -> Bool {
        applicationExecutionPolicy.isLatencySensitive(at: now)
    }

    var shouldContinueInteractiveBurst: Bool {
        lock.lock()
        let now = DispatchTime.now().uptimeNanoseconds
        let latencySensitive = isTouchLatencySensitiveLocked(now: now)
        let baseline = touchBurstBaselineDisplayGeneration
        lock.unlock()
        guard latencySensitive else { return false }
        return (machine.virtioDisplay.displayGeneration ?? 0) <= baseline
    }

    var continuousExecutionPacingGeneration: UInt64? {
        lock.lock()
        // Observe before checking policy: input/IRQ/frame activity after this
        // point must invalidate even a not-yet-registered pacing wait.
        let generation = hostWakeSignal.currentGeneration
        let now = DispatchTime.now().uptimeNanoseconds
        let awaitingFrame = applicationExecutionPolicy.isAwaitingPresentation(at: now)
        let shouldPace = shellPromptSeen && displayContentVisible &&
            !lastRunSliceObservedWFI &&
            pendingInputReadIndex >= pendingInput.count &&
            pendingTouches.isEmpty && pendingKeyboardEvents.isEmpty &&
            !isTouchLatencySensitiveLocked(now: now)
        lock.unlock()
        let shouldWait = shouldPace && !awaitingFrame && !networkBridge.hasPendingAsynchronousTraffic
        machine.parallelVCPUCluster?.setContinuousExecutionPacing(enabled: shouldWait)
        return shouldWait ? generation : nil
    }

    func waitForContinuousExecutionPacing(
        after generation: UInt64, timeoutNanoseconds: UInt64
    ) async {
        // A timer on a runnable vCPU is sampled by the interpreter. No
        // separate host thread will wake this task when that timer expires.
        let delay = machine.parallelVCPUCluster == nil ? timeoutNanoseconds :
            min(timeoutNanoseconds, machine.vm.hostTimerWaitNanoseconds ?? timeoutNanoseconds)
        guard delay > 0 else { return }
        let started = DispatchTime.now().uptimeNanoseconds
        await hostWakeSignal.wait(after: generation, timeoutNanoseconds: delay)
        let elapsed = DispatchTime.now().uptimeNanoseconds &- started
        let generationChanged = hostWakeSignal.currentGeneration != generation
        recordPrimaryPacingWait(
            requested: delay, elapsed: elapsed, generationChanged: generationChanged
        )
    }

    private func recordPrimaryPacingWait(
        requested: UInt64, elapsed: UInt64, generationChanged: Bool
    ) {
        lock.lock()
        primaryPacingWaitCount &+= 1
        primaryPacingRequestedNanoseconds &+= requested
        primaryPacingElapsedNanoseconds &+= elapsed
        primaryPacingMaximumNanoseconds = max(primaryPacingMaximumNanoseconds, elapsed)
        if generationChanged { primaryPacingGenerationChanges &+= 1 }
        lock.unlock()
    }

    func preferredRunSliceSteps(
        bootSteps: Int,
        interactiveSteps: Int,
        idleSteps: Int,
        pendingInputSteps: Int
    ) -> Int {
        lock.lock()
        let result: Int
        let now = DispatchTime.now().uptimeNanoseconds
        if isTouchLatencySensitiveLocked(now: now) ||
            pendingInputReadIndex < pendingInput.count ||
            !pendingTouches.isEmpty ||
            !pendingKeyboardEvents.isEmpty {
            result = pendingInputSteps
        } else if isApplicationLaunchLatencySensitiveLocked(now: now) {
            result = pendingInputSteps
        } else if (shellPromptSeen || interactiveWorkloadReady) && lastRunSliceObservedWFI &&
                    !networkBridge.hasPendingAsynchronousTraffic {
            result = idleSteps
        } else if shellPromptSeen || interactiveWorkloadReady {
            result = interactiveSteps
        } else {
            result = machine.parallelVCPUCluster?.batchPrimary == true ? bootSteps * 4 : bootSteps
        }
        lock.unlock()
        return result
    }

    func runSlice(maxSteps: Int) throws -> RunResult {
        try machine.parallelVCPUCluster?.checkForFailure()
        // Only the runner may access live interpreter state between slices.
        lock.lock()
        let saveCache = cacheSavePending
        let resetProfile = hotPCResetPending
        cacheSavePending = false
        hotPCResetPending = false
        lock.unlock()
        if saveCache { (machine.vm.backend as? SoftwareARM64Backend)?.saveACECache() }
        if resetProfile { (machine.vm.backend as? SoftwareARM64Backend)?.resetNativeHotPCProfile() }
        let initialWaitForInterruptCount = machine.vm.waitForInterruptCount
        defer {
            lock.lock()
            lastRunSliceObservedWFI = machine.vm.virtualCPUCount > 1 || machine.vm.hostCounterTicksPerSecond != nil
                ? machine.vm.activeVirtualCPUIsWaitingForInterrupt
                : machine.vm.waitForInterruptCount != initialWaitForInterruptCount
            lock.unlock()
            flushUARTOutput()
        }
        let input = drainInput(maxCount: machine.uart.receiveFIFOAvailableCapacity)
        if !input.isEmpty {
            machine.uart.injectReceiveBytes(input)
        }
        let touches = drainTouches()
        if !touches.isEmpty {
            if touches.contains(where: { $0.phase == .down }) {
                (machine.vm.backend as? SoftwareARM64Backend)?
                    .resetNativeHotPCProfile()
            }
            let injectionTime = DispatchTime.now().uptimeNanoseconds
            let baselineGeneration = machine.virtioDisplay.displayGeneration ?? 0
            lock.lock()
            touchDeliverySlicePending = true
            touchSchedulingDeliveryTargetFrameCount = Int.max
            touchBurstBaselineDisplayGeneration = baselineGeneration
            lock.unlock()
            machine.virtioInput.enqueueTouches(touches)
            // Identity is retained through host admission, not across evdev.
            // Injection is not guest delivery, handling, or a frame response.
            for touch in touches {
                performanceTimeline.recordInputDisposition(touch.traceIdentity,
                    reason: "injectedUncorrelated", atNanoseconds: injectionTime)
            }
            let deliveryProgress =
                machine.virtioInput.inputFrameDeliveryProgress
            lock.lock()
            touchSchedulingDeliveryTargetFrameCount = deliveryProgress.target
            lock.unlock()
            noteTouchDeliveredIfNeeded()
        }
        for event in drainKeyboardEvents() {
            machine.virtioKeyboard.enqueueKey(code: event.code, value: event.value)
        }
        let initialLatencySensitive = hasLatencySensitiveTouch
        let initialApplicationLaunch = hasLatencySensitiveApplicationLaunch
        configureExecutionProfile(
            touchActive: initialLatencySensitive,
            deliveryPending: hasPendingTouchDeliverySlice,
            touchContactActive: hasActiveTouchContact,
            applicationLaunchActive: initialApplicationLaunch
        )
        if !initialLatencySensitive {
            machine.virtioNetwork.pumpNetworkReceiveQueue()
        }
        var stepsRemaining = maxSteps
        var totalSteps = 0
        var lastException: ARM64ExceptionTraceEntry?

        while stepsRemaining > 0 {
            let responsivenessBudget: Int
            if hasPendingInput {
                responsivenessBudget = Self.pendingInputChunkRunSliceSteps
            } else if hasLatencySensitiveTouch {
                responsivenessBudget = hasPendingTouchDeliverySlice
                    ? Self.touchDeliveryChunkRunSliceSteps
                    : Self.touchRenderingChunkRunSliceSteps
            } else if hasLatencySensitiveApplicationLaunch {
                responsivenessBudget = Self.applicationLaunchChunkRunSliceSteps
            } else if hasSeenShellPrompt {
                responsivenessBudget = Self.interactiveChunkRunSliceSteps
            } else {
                responsivenessBudget = Self.bootChunkRunSliceSteps * (machine.parallelVCPUCluster?.batchPrimary == true ? 4 : 1)
            }
            var stepBudget = min(stepsRemaining, responsivenessBudget)
            let latencySensitive = hasLatencySensitiveTouch
            let applicationLaunchActive = hasLatencySensitiveApplicationLaunch
            let interactiveLatencySensitive =
                latencySensitive || applicationLaunchActive
            let deliveryPending = hasPendingTouchDeliverySlice
            configureExecutionProfile(
                touchActive: latencySensitive,
                deliveryPending: deliveryPending,
                touchContactActive: hasActiveTouchContact,
                applicationLaunchActive: applicationLaunchActive
            )
            if shouldUseFrequentNetworkPumps && !interactiveLatencySensitive {
                stepBudget = min(stepBudget, Self.networkPumpRunSliceSteps)
            }
            let result = try machine.parallelVCPUCluster?.runPrimary(
                maxSteps: stepBudget, responsive: interactiveLatencySensitive || hasPendingInput
            ) ?? machine.vm.run(maxSteps: stepBudget)
            try machine.parallelVCPUCluster?.checkForFailure()
            totalSteps += result.steps
            lastException = result.lastException
            flushUARTOutput()
            if !interactiveLatencySensitive {
                machine.virtioNetwork.pumpNetworkReceiveQueue()
            }
            noteTouchDeliveredIfNeeded()

            if latencySensitive && !shouldContinueInteractiveBurst {
                return RunResult(
                    steps: totalSteps,
                    stopReason: .maxSteps(totalSteps),
                    lastException: lastException
                )
            }

            guard case .maxSteps = result.stopReason else {
                return RunResult(steps: totalSteps, stopReason: result.stopReason, lastException: lastException)
            }
            guard result.steps > 0 else {
                return RunResult(steps: totalSteps, stopReason: result.stopReason, lastException: lastException)
            }
            if result.steps < stepBudget {
                return RunResult(steps: totalSteps, stopReason: result.stopReason, lastException: lastException)
            }
            stepsRemaining -= result.steps
            if hasPendingInput {
                return RunResult(
                    steps: totalSteps,
                    stopReason: .maxSteps(totalSteps),
                    lastException: lastException
                )
            }
        }

        return RunResult(steps: totalSteps, stopReason: .maxSteps(maxSteps), lastException: lastException)
    }

    var hostIdleWaitGeneration: UInt64? {
        lock.lock()
        let generation = hostWakeSignal.currentGeneration
        let now = DispatchTime.now().uptimeNanoseconds
        let parallel = machine.parallelVCPUCluster != nil
        let shouldIdle = (parallel || shellPromptSeen || interactiveWorkloadReady) &&
            lastRunSliceObservedWFI &&
            pendingInputReadIndex >= pendingInput.count &&
            pendingTouches.isEmpty &&
            pendingKeyboardEvents.isEmpty &&
            !isTouchLatencySensitiveLocked(now: now)
        lock.unlock()

        guard shouldIdle, !networkBridge.hasPendingAsynchronousTraffic else { return nil }
        // Independent workers service their own interrupts. Cooperative
        // execution still needs the host task to service every guest CPU.
        if parallel {
            guard machine.vm.interruptController.peekPending(targetVCPU: 0) == nil else { return nil }
        } else if machine.vm.hasPendingInterruptForAnyVirtualCPU {
            return nil
        }
        return generation
    }

    func waitForHostActivity(after generation: UInt64) async {
        // During boot a secondary can make progress on the serial console
        // without raising an interrupt on the primary.
        let maximumWait = lock.withLock {
            machine.parallelVCPUCluster != nil && !shellPromptSeen && !interactiveWorkloadReady
                ? Self.normalWallClockRunBudgetNanoseconds : Self.maximumIdleTimerWaitNanoseconds
        }
        let timerWait = machine.vm.hostTimerWaitNanoseconds ?? maximumWait
        await hostWakeSignal.wait(
            after: generation,
            timeoutNanoseconds: min(timerWait, maximumWait)
        )
    }

    func traceTail() -> String? {
        guard let last = machine.vm.exceptionTrace.last else { return nil }
        return "\(last.source.rawValue) return=\(Self.hex(last.returnAddress)) pc=\(Self.hex(pc))"
    }

    func persistDiskImageIfNeeded() throws {
        guard diskPersistenceURL != nil else {
            return
        }

        persistenceLock.lock()
        if diskPersistenceCompleted {
            persistenceLock.unlock()
            return
        }
        diskPersistenceCompleted = true
        persistenceLock.unlock()

        do {
            try machine.virtioBlock.flushStorage()
        } catch {
            persistenceLock.lock()
            diskPersistenceCompleted = false
            persistenceLock.unlock()
            throw error
        }
    }

    func executionCounters() -> (native: Int, fallback: Int) {
        guard let totals = (machine.vm.backend as? SoftwareARM64Backend)?
            .executionTotals() else {
            return (0, 0)
        }
        return (totals.nativeSteps, totals.fallbackSteps)
    }

    private func executionMilestoneSnapshot() -> VMExecutionMilestoneSnapshot {
        let counters = executionCounters()
        let cluster = machine.parallelVCPUCluster
        let secondaryTotals = cluster?.secondaryExecutionTotals ?? (
            nativeSteps: UInt64(0),
            fallbackSteps: UInt64(0)
        )
        return VMExecutionMilestoneSnapshot(
            primaryNativeSteps: counters.native,
            primaryFallbackSteps: counters.fallback,
            secondarySteps: cluster?.secondaryExecutedSteps ?? 0,
            secondaryNativeSteps: secondaryTotals.nativeSteps,
            secondaryFallbackSteps: secondaryTotals.fallbackSteps
        )
    }

    func performanceReport() -> String {
        let softwareBackend = machine.vm.backend as? SoftwareARM64Backend
        let snapshot = softwareBackend?.performanceSnapshot(unsupportedLimit: 3)
        let latency = latestInputLatencyMilliseconds()
        let nativeSteps = snapshot?.nativeBasicBlockSteps ?? 0
        let fallbackSteps = (snapshot?.decodedBasicBlockSteps ?? 0) + (snapshot?.swiftFallbackSingleInstructionSteps ?? 0)
        let nativeMS = Double(snapshot?.nativeBasicBlockNanoseconds ?? 0) / 1_000_000
        let fallbackMS = Double((snapshot?.decodedBasicBlockNanoseconds ?? 0) + (snapshot?.singleInstructionNanoseconds ?? 0)) / 1_000_000
        let nativeRate = nativeMS > 0 ? Double(nativeSteps) / nativeMS : 0
        let fallbackRate = fallbackMS > 0 ? Double(fallbackSteps) / fallbackMS : 0
        let throughputText = nativeMS > 0 || fallbackMS > 0
            ? "native \(Int(nativeRate.rounded()))k/s fallback \(Int(fallbackRate.rounded()))k/s"
            : "native \(nativeSteps.formatted()) fallback \(fallbackSteps.formatted())"
        let fallback = snapshot?.nativeIneligibleGadgets.first.map { " missing=\($0.name)" }
            ?? snapshot?.decodedFallbackGadgets.first.map { " hot=\($0.name)" }
            ?? ""
        let generic = (snapshot?.nativeGenericDispatches ?? 0) > 0
            ? " generic=\(snapshot?.nativeGenericDispatches ?? 0)"
            : ""
        let semanticFastPath = (softwareBackend?.nativeSemanticFastPathHits ?? 0) > 0
            ? " sfp=\(softwareBackend?.nativeSemanticFastPathHits ?? 0)" +
                "/\(softwareBackend?.nativeSemanticFastPathSteps ?? 0)"
            : ""
        let trace: String
        if let snapshot {
            let superblocks = " sb=\(snapshot.nativeSuperblockBlocks)/\(snapshot.nativeSuperblockDispatches)/f\(snapshot.nativeSuperblockFrontHits)"
            let directLinks = " dl=\(snapshot.nativeDirectLinkHits)/\(snapshot.nativeDirectLinkMisses)"
            let instructionTLB = " itlb=\(snapshot.nativeInstructionTLBHits)/\(snapshot.nativeInstructionTLBMisses)" +
                ":h\(snapshot.nativeInstructionTLBHotHits)" +
                ":c\(snapshot.nativeInstructionTLBColdMisses)" +
                ":x\(snapshot.nativeInstructionTLBConflictMisses)" +
                ":i\(snapshot.nativeInstructionTLBInvalidationMisses)"
            let dataTLB = " dtlb=r\(snapshot.nativeReadTLBHits)/\(snapshot.nativeReadTLBMisses)" +
                ":w\(snapshot.nativeWriteTLBHits)/\(snapshot.nativeWriteTLBMisses)"
            let blockCache = " bc=\(snapshot.nativeBlockCacheHits)/\(snapshot.nativeBlockCacheMisses)"
            let prefetch = " pf\(snapshot.nativeBatchPrefetchLimit)=\(snapshot.nativeBatchPrefetchHits)/\(snapshot.nativeBatchPrefetchedBlocks)"
            let unusedPrefetch = " pfu=\(snapshot.nativeBatchPrefetchUnused)"
            let decodeWindow = " dw=\(snapshot.nativeDecodeWindowHits)/\(snapshot.nativeDecodeWindowMisses)"
            let ace = snapshot.ace.map {
                " ace=\($0.blockVisits)/\($0.plannedBlocks)/\($0.tokenDispatches)/\($0.fusedSteps)"
            } ?? ""
            trace = superblocks + directLinks + instructionTLB + dataTLB + blockCache +
                prefetch + unusedPrefetch + decodeWindow + ace
        } else {
            trace = ""
        }
        let unsupported = snapshot?.unsupportedInstructions.first.map {
            " unsupported=0x\(String($0.instruction, radix: 16))/\($0.count)"
        } ?? ""
        let hotSamples = softwareBackend?.nativeHotPCSnapshot(limit: 32) ?? []
        let entries = hotSamples.map { entry in
            ["vcpu": "0", "pc": Self.hex(entry.pc), "samples": String(entry.samples),
             "lr": Self.hex(entry.linkRegister),
             "instructions": entry.instructions.map { String(format: "%08x", $0) }.joined(separator: " ")]
        }
        lock.lock()
        latestHotPCProfile = entries
        lock.unlock()
        let hotPCs = hotSamples.prefix(3).map {
                let words = $0.instructions
                    .map { String(format: "%08x", $0) }
                    .joined(separator: ".")
                return "\(Self.hex($0.pc))/\($0.samples)/lr\(Self.hex($0.linkRegister))/\(words)"
            }
            .joined(separator: ",")
        let hotPCTrace = hotPCs.isEmpty ? "" : " hpc=\(hotPCs)"
        let network = " net=tx\(networkBridge.transmittedFrameCount)" +
            "/gen\(networkBridge.generatedFrameCount)" +
            "/rx\(networkBridge.pendingReceiveFrameCount)" +
            "/tcp\(networkBridge.activeTCPConnectionCount)"
        let displayDiagnostics = machine.virtioDisplay.displayDiagnostics
        let display = displayDiagnostics.isEmpty ? "" : " \(displayDiagnostics)"
        let metalDiagnostics = graphicsAccelerator?.diagnosticsSummary ?? ""
        let metal = metalDiagnostics.isEmpty ? "" : " \(metalDiagnostics)"
        let presentation = displayCommitSignal.diagnosticsSummary
        let latencyText = latency.map { " input=\(String(format: "%.1f", $0))ms" } ?? ""
        let touch = touchPipelineDiagnostics()
        let interruptDiagnostics: String
#if targetEnvironment(simulator)
        let controller = machine.vm.interruptController
        let diagnostics = controller.diagnostics()
        let pending = diagnostics.pendingLines.contains(33) ? 1 : 0
        let active = diagnostics.activeLines.contains(33) ? 1 : 0
        let enabled = diagnostics.enabledLines.contains(33) ? 1 : 0
        interruptDiagnostics =
            " uart=rx\(machine.uart.receiveFIFOCount)" +
            "/raw\(String(machine.uart.rawInterruptStatusValue, radix: 16))" +
            "/mask\(String(machine.uart.interruptMaskValue, radix: 16))" +
            "/t\(String(controller.targetMask(line: 33), radix: 16))" +
            "/p\(pending)/a\(active)/e\(enabled)"
#else
        interruptDiagnostics = ""
#endif
        let translationDiagnostics: String
#if targetEnvironment(simulator)
        let tcr = machine.vm.systemRegisters.rawValue(for: ARM64SystemRegister.tcrEL1)
        let ttbr0 = machine.vm.systemRegisters.rawValue(for: ARM64SystemRegister.ttbr0EL1)
        let ttbr1 = machine.vm.systemRegisters.rawValue(for: ARM64SystemRegister.ttbr1EL1)
        let firstTranslationFault = machine.vm.exceptionTrace.first {
            $0.source == .translationFault
        }
        let firstFaultDiagnostics: String
        if let firstTranslationFault {
            let address = firstTranslationFault.faultAddress.map(Self.hex) ?? "none"
            let status = firstTranslationFault.faultStatusCode
                .map { String($0.rawValue) } ?? "none"
            firstFaultDiagnostics =
                " first-fault=\(address)/\(status)" +
                "@\(Self.hex(firstTranslationFault.returnAddress))"
        } else {
            firstFaultDiagnostics = " first-fault=none"
        }
        if let fault = machine.vm.lastException {
            let faultAddress = fault.faultAddress.map(Self.hex) ?? "none"
            let status = fault.faultStatusCode.map { String($0.rawValue) } ?? "none"
            translationDiagnostics =
                " tcr=\(Self.hex(tcr)) ttbr0=\(Self.hex(ttbr0))" +
                " ttbr1=\(Self.hex(ttbr1)) exception=\(fault.source.rawValue)" +
                " ec=\(fault.exceptionClass.rawValue) iss=\(Self.hex(fault.iss))" +
                " far=\(faultAddress) fault-status=\(status)" +
                " return=\(Self.hex(fault.returnAddress))\(firstFaultDiagnostics)"
        } else {
            translationDiagnostics =
                " tcr=\(Self.hex(tcr)) ttbr0=\(Self.hex(ttbr0))" +
                " ttbr1=\(Self.hex(ttbr1)) exception=none\(firstFaultDiagnostics)"
        }
#else
        translationDiagnostics = ""
#endif
        let virtualCPUDetails: String
#if targetEnvironment(simulator)
        virtualCPUDetails = machine.vm.virtualCPUStates.map { state in
            let lifecycle = String(state.lifecycle.rawValue.prefix(1))
            return "\(state.id):\(lifecycle)@\(Self.hex(state.cpu.pc))" +
                "/sp\(Self.hex(state.cpu.sp))/el\(state.cpu.currentExceptionLevel)"
        }.joined(separator: ",")
#else
        virtualCPUDetails = ""
#endif
        let virtualCPUs = " vcpu=\(machine.vm.activeVCPUID + 1)/\(machine.vm.virtualCPUCount)" +
            "/w\(machine.vm.waitingVirtualCPUCount)" +
            (virtualCPUDetails.isEmpty ? "" : "[\(virtualCPUDetails)]")
        let parallelVCPUs = machine.parallelVCPUCluster?.diagnosticsSummary ?? ""
        let timelineSnapshot = performanceTimeline.snapshot()
        let shellMilliseconds = timelineSnapshot.elapsedMilliseconds[
            VMPerformanceMilestone.shellPrompt.rawValue
        ]
        let frameMilliseconds = timelineSnapshot.elapsedMilliseconds[
            VMPerformanceMilestone.firstVisibleFrame.rawValue
        ]
        let workloadStartMilliseconds = timelineSnapshot.elapsedMilliseconds[
            VMPerformanceMilestone.interactiveWorkloadStarted.rawValue
        ]
        let workloadReadyMilliseconds = timelineSnapshot.elapsedMilliseconds[
            VMPerformanceMilestone.interactiveWorkloadReady.rawValue
        ]
        let bootTimeline = " boot=" +
            (shellMilliseconds.map { String(format: "%.0f", $0) } ?? "-") + "/" +
            (frameMilliseconds.map { String(format: "%.0f", $0) } ?? "-") + "ms"
        let workloadTimeline = " workload=" +
            (workloadStartMilliseconds.map { String(format: "%.0f", $0) } ?? "-") + "/" +
            (workloadReadyMilliseconds.map { String(format: "%.0f", $0) } ?? "-") + "ms"
        return "\(throughputText)\(fallback)\(unsupported)\(latencyText)\(virtualCPUs)\(parallelVCPUs)" +
            " pc=\(Self.hex(machine.vm.cpu.pc))\(network)\(display)\(metal)\(presentation)" +
            "\(touch)\(interruptDiagnostics)\(trace)\(generic)\(semanticFastPath)\(hotPCTrace)" +
            "\(translationDiagnostics)\(bootTimeline)\(workloadTimeline)"
    }

    var displayCommitSnapshot: DisplayCommitSignal.Snapshot {
        displayCommitSignal.snapshot
    }

    func waitForDisplayCommit(after generation: UInt64) async {
        await displayCommitSignal.wait(after: generation)
    }

    func displayFrameMetadata(
        afterGeneration previousGeneration: UInt64?
    ) -> VirtualFramebufferFrameMetadata? {
        guard let metadata = machine.virtioDisplay.displayFrameMetadata(
            afterGeneration: previousGeneration
        ) else {
            return nil
        }
        noteVisibleDisplayContent(metadata: metadata)
#if targetEnvironment(simulator)
        dumpFramebufferForDiagnostics()
#endif
        return metadata
    }

    func withDisplayFrameBytes(
        afterGeneration previousGeneration: UInt64?,
        _ body: (VirtualFramebufferFrameMetadata, UnsafeRawBufferPointer) -> Void
    ) -> VirtualFramebufferFrameMetadata? {
        machine.virtioDisplay.withDisplayFrameBytes(
            afterGeneration: previousGeneration,
            body
        )
    }

    func displayFrameLease(
        afterGeneration previousGeneration: UInt64?
    ) -> VirtualFramebufferFrameLease? {
        machine.virtioDisplay.displayFrameLease(
            afterGeneration: previousGeneration
        )
    }

    func recordDisplayPublished(
        _ metadata: VirtualFramebufferFrameMetadata,
        publishedAtNanoseconds: UInt64
    ) {
        noteTouchDeliveredIfNeeded()
        displayCommitSignal.notePublished(
            metadata: metadata,
            timestampNanoseconds: publishedAtNanoseconds
        )
        performanceTimeline.recordFramePublished(
            generation: metadata.generation,
            committedAtNanoseconds: metadata.commitTimestampNanoseconds,
            publishedAtNanoseconds: publishedAtNanoseconds,
            damagedByteCount: metadata.damagedByteCount
        )

        lock.lock()
        interactionExecutionPolicy.frame(at: publishedAtNanoseconds)
        lock.unlock()
        // Publishing still wakes execution; attribution never controls boosts or wakes.
        hostWakeSignal.signal()
    }

    func recordDisplayPresented(
        generation: UInt64,
        uploadedBytes: Int,
        presentedAtNanoseconds: UInt64
    ) {
        displayCommitSignal.notePresented(
            generation: generation,
            uploadedBytes: uploadedBytes,
            timestampNanoseconds: presentedAtNanoseconds
        )
        let recordedInteraction = performanceTimeline.recordFramePresented(
            generation: generation,
            presentedAtNanoseconds: presentedAtNanoseconds,
            uploadedByteCount: uploadedBytes
        )
        lock.lock()
        let shouldWriteMetrics = !wrotePresentedFrameMetrics
        wrotePresentedFrameMetrics = true
        lock.unlock()
        if shouldWriteMetrics || recordedInteraction {
            writePerformanceMetrics()
        }
    }

    func beginInteractiveWorkloadProfile() {
        _ = performanceTimeline.mark(
            .interactiveWorkloadStarted,
            execution: executionMilestoneSnapshot()
        )
        lock.lock()
        hotPCResetPending = true
        lock.unlock()
        writePerformanceMetrics()
    }

    private func noteVisibleDisplayContent(metadata: VirtualFramebufferFrameMetadata) {
        lock.lock()
        let shellIsReady = shellPromptSeen
        let alreadyVisible = displayContentVisible
        let blankedAfterShell = displayBlankedAfterShell
        lock.unlock()
        guard shellIsReady, !alreadyVisible else {
            return
        }

        var foundVisiblePixel = false
        let previousGeneration = metadata.generation == 0 ? nil : metadata.generation - 1
        _ = machine.virtioDisplay.withDisplayFrameBytes(
            afterGeneration: previousGeneration
        ) { frame, bytes in
            guard frame.bytesPerPixel >= 3 else { return }
            let totalDamagePixels = max(
                1,
                frame.damage.reduce(0) { partial, rectangle in
                    partial + rectangle.width * rectangle.height
                }
            )
            let sampleBudget = 4_096
            for rectangle in frame.damage where !foundVisiblePixel {
                let rectanglePixels = rectangle.width * rectangle.height
                let rectangleBudget = max(
                    1,
                    sampleBudget * rectanglePixels / totalDamagePixels
                )
                let sampleStep = max(
                    1,
                    Int((Double(rectanglePixels) / Double(rectangleBudget)).squareRoot())
                )
                for y in stride(
                    from: rectangle.y,
                    to: rectangle.y + rectangle.height,
                    by: sampleStep
                ) {
                    for x in stride(
                        from: rectangle.x,
                        to: rectangle.x + rectangle.width,
                        by: sampleStep
                    ) {
                        let offset = y * frame.stride + x * frame.bytesPerPixel
                        guard offset + 2 < bytes.count else { continue }
                        if bytes[offset] > 16 || bytes[offset + 1] > 16 || bytes[offset + 2] > 16 {
                            foundVisiblePixel = true
                            break
                        }
                    }
                    if foundVisiblePixel { break }
                }
            }
        }
        guard foundVisiblePixel else {
            lock.lock()
            displayBlankedAfterShell = true
            lock.unlock()
            return
        }
        guard blankedAfterShell else {
            return
        }
        lock.lock()
        displayContentVisible = true
        lock.unlock()
        if performanceTimeline.mark(
            .firstVisibleFrame,
            execution: executionMilestoneSnapshot()
        ) {
            writePerformanceMetrics()
        }
    }

#if targetEnvironment(simulator)
    private func dumpFramebufferForDiagnostics() {
        let now = DispatchTime.now().uptimeNanoseconds
        guard lastFramebufferDumpNanoseconds == 0 || now - lastFramebufferDumpNanoseconds >= 2_000_000_000 else {
            return
        }
        lastFramebufferDumpNanoseconds = now
        guard let cacheDirectory = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask).first else {
            return
        }
        guard let snapshot = machine.virtioDisplay.displaySnapshot() else {
            return
        }
        try? Data(snapshot.pixels).write(
            to: cacheDirectory.appendingPathComponent("pinecone-framebuffer.raw"),
            options: .atomic
        )
        if let backingSnapshot = machine.virtioDisplay.displayBackingSnapshot(memory: machine.vm.memory) {
            try? Data(backingSnapshot.pixels).write(
                to: cacheDirectory.appendingPathComponent("pinecone-framebuffer-backing.raw"),
                options: .atomic
            )
        }
    }
#endif

    private static func hex(_ value: UInt64) -> String {
        "0x" + String(value, radix: 16)
    }

    private func drainInput(maxCount: Int) -> [UInt8] {
        lock.lock()
        defer { lock.unlock() }

        let availableCount = pendingInput.count - pendingInputReadIndex
        let count = min(max(0, maxCount), availableCount)
        guard count > 0 else {
            return []
        }

        let startIndex = pendingInputReadIndex
        let endIndex = startIndex + count
        let bytes = Array(pendingInput[startIndex..<endIndex])
        pendingInputReadIndex = endIndex
        compactPendingInputLockedIfNeeded(force: pendingInputReadIndex == pendingInput.count)
        return bytes
    }

    private func compactPendingInputLockedIfNeeded(force: Bool) {
        guard pendingInputReadIndex > 0 else {
            return
        }

        if force ||
            (pendingInputReadIndex >= 4_096 && pendingInputReadIndex * 2 >= pendingInput.count) {
            pendingInput.removeFirst(pendingInputReadIndex)
            pendingInputReadIndex = 0
        }
    }

    private func drainTouches() -> [TouchEvent] {
        let capacity = machine.virtioInput.availableTouchSampleCapacity
        lock.lock()
        defer { lock.unlock() }

        let events = pendingTouches.drain(maxCount: capacity)
        drainedTouchEventCount += events.count
        return events
    }

    private var hasPendingTouchDeliverySlice: Bool {
        lock.lock()
        let pending = touchDeliverySlicePending
        lock.unlock()
        return pending
    }

    private var hasActiveTouchContact: Bool {
        lock.lock()
        let active = touchInteractionActive
        lock.unlock()
        return active
    }

    private func configureExecutionProfile(
        touchActive: Bool,
        deliveryPending: Bool,
        touchContactActive: Bool,
        applicationLaunchActive: Bool
    ) {
        if touchActive || applicationLaunchActive {
            machine.parallelVCPUCluster?.setContinuousExecutionPacing(enabled: false)
        }
        let profile: ExecutionProfile
        if touchActive {
            if deliveryPending {
                profile = .touchDelivery
            } else {
                profile = touchContactActive ? .touchTracking : .touchRendering
            }
        } else if applicationLaunchActive {
            profile = .applicationLaunch
        } else {
            profile = .normal
        }
        lock.lock()
        guard executionProfile != profile else {
            lock.unlock()
            return
        }
        executionProfile = profile
        lock.unlock()

        let wallClockBudget: UInt64
        let checkpointInterval: UInt64
        let secondaryRunStepBudget: Int
        switch profile {
        case .touchDelivery:
            wallClockBudget = Self.touchDeliveryWallClockRunBudgetNanoseconds
            checkpointInterval = 1_024
            secondaryRunStepBudget = Self.touchDeliverySecondaryRunSliceSteps
        case .touchTracking:
            wallClockBudget = Self.touchTrackingWallClockRunBudgetNanoseconds
            checkpointInterval = 2_048
            secondaryRunStepBudget = Self.touchTrackingSecondaryRunSliceSteps
        case .touchRendering:
            wallClockBudget = Self.touchRenderingWallClockRunBudgetNanoseconds
            checkpointInterval = 4_096
            secondaryRunStepBudget = Self.touchRenderingSecondaryRunSliceSteps
        case .applicationLaunch:
            wallClockBudget = Self.applicationLaunchWallClockRunBudgetNanoseconds
            checkpointInterval = 8_192
            secondaryRunStepBudget = Self.applicationLaunchSecondaryRunSliceSteps
        case .normal:
            wallClockBudget = Self.normalWallClockRunBudgetNanoseconds
            checkpointInterval = 4_096
            secondaryRunStepBudget = Self.normalSecondaryRunSliceSteps
        }
        machine.vm.wallClockRunBudgetNanoseconds = wallClockBudget
        machine.vm.nativeCheckpointBlockInterval = checkpointInterval
        machine.parallelVCPUCluster?.configureRunBudget(
            wallClockRunBudgetNanoseconds: wallClockBudget,
            nativeCheckpointBlockInterval: checkpointInterval,
            secondaryRunStepBudget: secondaryRunStepBudget,
            responsive: profile != .normal
        )
    }

    private func noteTouchDeliveredIfNeeded() {
        let deliveryProgress = machine.virtioInput.inputFrameDeliveryProgress

        lock.lock()
        if touchDeliverySlicePending,
           touchSchedulingDeliveryTargetFrameCount > 0,
           deliveryProgress.delivered >=
             touchSchedulingDeliveryTargetFrameCount {
            touchDeliverySlicePending = false
            touchSchedulingDeliveryTargetFrameCount = 0
        }
        lock.unlock()
    }

    private func isTouchLatencySensitiveLocked(now: UInt64) -> Bool {
        interactionExecutionPolicy.isLatencySensitive(at: now)
    }

    private func touchPipelineDiagnostics() -> String {
        lock.lock()
        let queued = queuedTouchEventCount
        let drained = drainedTouchEventCount
        let dropped = droppedTouchEventCount
        // Cumulative host wall-clock waits, not CPU time or per-input attribution.
        // A changed generation is an observation, not proof of the wake cause.
        let pacing = " primaryPacingWaits=\(primaryPacingWaitCount)" +
            " requestedNs=\(primaryPacingRequestedNanoseconds)" +
            " elapsedNs=\(primaryPacingElapsedNanoseconds)" +
            " maxNs=\(primaryPacingMaximumNanoseconds)" +
            " generationChanged=\(primaryPacingGenerationChanges)"
        lock.unlock()
        guard queued > 0 else {
            return ""
        }
        return " hosttouch=\(queued)/\(drained)/\(dropped)" +
            " inputFrameCorrelation=unavailable \(machine.virtioInput.inputDiagnostics)\(pacing)"
    }

    private func drainKeyboardEvents() -> [GuestKeyboardEvent] {
        lock.lock()
        defer { lock.unlock() }

        var events: [GuestKeyboardEvent] = []
        swap(&events, &pendingKeyboardEvents)
        return events
    }

    private func flushUARTOutput() {
        let output = uartOutputBuffer.drain()
        if !output.isEmpty {
            recordShellPromptIfNeeded(output)
            recordInputLatencyIfNeeded()
            let visible = guestControlConsoleFilter.append(output)
            if !visible.isEmpty { onUART(visible) }
        }
    }

    private func latestInputLatencyMilliseconds() -> Double? {
        lock.lock()
        let latency = lastInputLatencyNanoseconds
        lock.unlock()
        return latency.map { Double($0) / 1_000_000 }
    }

    private func recordInputLatencyIfNeeded() {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.lock()
        if let pendingInputTimestamp {
            lastInputLatencyNanoseconds = now &- pendingInputTimestamp
            self.pendingInputTimestamp = nil
        }
        lock.unlock()
    }

    private func recordShellPromptIfNeeded(_ bytes: [UInt8]) {
#if targetEnvironment(simulator)
        var applicationCommand: String?
#endif
        lock.lock()
        let guestRecords = guestTraceDecoder.appendRecords(bytes)
        uartPromptTail += String(decoding: bytes, as: UTF8.self)
        if uartPromptTail.count > 1_024 {
            uartPromptTail.removeFirst(uartPromptTail.count - 1_024)
        }
        let foundPrompt = !shellPromptSeen && (
            uartPromptTail.contains("arm64viz-root:~#") ||
                uartPromptTail.contains("arm64viz-root #")
        )
        let foundWorkloadReady = !interactiveWorkloadReady && uartPromptTail.contains("Phosh ready after")
        if foundPrompt {
            shellPromptSeen = true
            displayContentVisible = false
            displayBlankedAfterShell = false
        }
        if foundWorkloadReady {
            interactiveWorkloadReady = true
#if targetEnvironment(simulator)
            applicationCommand = MobileOSHostModel.simulatorApplicationCommand
#endif
        }
        lock.unlock()
        for record in guestRecords {
            if case .graphics(let event) = record {
                performanceTimeline.recordGuestGraphics(event)
                continue
            }
            let now = DispatchTime.now().uptimeNanoseconds
            lock.lock()
            let effect = stopRequested ? .ignored : applicationExecutionPolicy.handle(record, at: now)
            if effect == .requested {
                lastHostActivityNanoseconds = now
            }
            lock.unlock()
            if effect == .requested {
                if performanceTimeline.mark(.applicationLaunchRequested,
                    execution: executionMilestoneSnapshot()) {
                    (machine.vm.backend as? SoftwareARM64Backend)?.resetNativeHotPCProfile()
                }
            } else if effect == .presented {
                _ = performanceTimeline.mark(.applicationSurfacePresented,
                    execution: executionMilestoneSnapshot())
            }
        }
        if !guestRecords.isEmpty { writePerformanceMetrics() }
        if foundPrompt, performanceTimeline.mark(
            .shellPrompt,
            execution: executionMilestoneSnapshot()
        ) {
            writePerformanceMetrics()
        }
        if foundWorkloadReady, performanceTimeline.mark(
            .interactiveWorkloadReady,
            execution: executionMilestoneSnapshot()
        ) {
            requestCacheSave()
            writePerformanceMetrics()
        }
#if targetEnvironment(simulator)
        if let applicationCommand { scheduleSimulatorApplication(applicationCommand) }
#endif
    }

#if targetEnvironment(simulator)
    /// Scripted launches use the ordinary Phosh swipe before the command.
    private func scheduleSimulatorApplication(_ command: String) {
        let environment = ProcessInfo.processInfo.environment
        let configuredDelayMilliseconds = environment[
            "PINECONE_SIMULATOR_POST_READY_DELAY_MS"
        ].flatMap { UInt32($0) }
        let commandDelayMilliseconds = configuredDelayMilliseconds ?? 2_000

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            guard let self else { return }
            let deadline = DispatchTime.now().uptimeNanoseconds + 60_000_000_000
            var visible = false
            repeat {
                self.lock.lock()
                visible = self.displayContentVisible
                let stopped = self.stopRequested
                self.lock.unlock()
                if stopped { return }
                if !visible { usleep(100_000) }
            } while !visible && DispatchTime.now().uptimeNanoseconds < deadline
            guard visible else { return }
            usleep(500_000)
            let x: UInt32 = 240
            let startY: UInt32 = 940
            let endY: UInt32 = 64
            let moveCount: UInt32 = 18
            self.queueTouch(TouchEvent(x: x, y: startY, isDown: true))
            for move in 1...moveCount {
                usleep(100_000)
                let distance = UInt64(startY - endY) * UInt64(move)
                let y = startY - UInt32(distance / UInt64(moveCount))
                self.queueTouch(TouchEvent(x: x, y: y, isDown: true))
            }
            usleep(100_000)
            self.queueTouch(TouchEvent(x: x, y: endY, isDown: false))
            if commandDelayMilliseconds > 0 {
                Thread.sleep(
                    forTimeInterval: Double(commandDelayMilliseconds) / 1_000
                )
            }
            self.queueInput(Array((command + "\n").utf8))
        }
    }
#endif

    // Coalesce guest trace bursts. Keep JSON encoding and disk writes off
    // the interpreter and display threads.
    private func writePerformanceMetrics() {
        lock.lock()
        let scheduled = metricsPending
        metricsPending = true
        lock.unlock()
        guard !scheduled else { return }
        metricsQueue.asyncAfter(deadline: .now() + .milliseconds(250)) { [weak self] in
            guard let self else { return }
            self.lock.lock()
            self.metricsPending = false
            let stopped = self.stopRequested
            self.lock.unlock()
            if !stopped { self.persistPerformanceMetrics() }
        }
    }

    private func persistPerformanceMetrics() {
        guard let cacheDirectory = FileManager.default.urls(
            for: .cachesDirectory,
            in: .userDomainMask
        ).first,
        let timelineData = try? JSONEncoder().encode(performanceTimeline.snapshot()),
        var report = try? JSONSerialization.jsonObject(with: timelineData) as? [String: Any]
        else {
            return
        }
        report["graphics"] = [
            "virtioGPU": machine.virtioDisplay.displayPerformanceCounters,
            "metal": graphicsAccelerator?.performanceCounters ?? [:],
        ]
        report["counterTicksPerHostSecond"] = machine.vm.hostCounterTicksPerSecond
        lock.lock()
        report["hotPCs"] = latestHotPCProfile
        lock.unlock()
        report["secondaryHotPCs"] = machine.parallelVCPUCluster?.secondaryHotPCProfile ?? []
        guard let data = try? JSONSerialization.data(
            withJSONObject: report,
            options: [.sortedKeys]
        ) else { return }
        try? data.write(
            to: cacheDirectory.appendingPathComponent("pinecone-performance.json"),
            options: .atomic
        )
    }

    private var shouldUseFrequentNetworkPumps: Bool {
        networkBridge.hasPendingAsynchronousTraffic
    }
}

private final class DisplayCommitSignal: @unchecked Sendable {
    struct Snapshot: Sendable {
        let generation: UInt64
        let timestampNanoseconds: UInt64
    }

    private let lock = NSLock()
    private var generation: UInt64 = 0
    private var timestampNanoseconds: UInt64 = 0
    private var waiters: [UUID: CheckedContinuation<Void, Never>] = [:]
    private var commitCount: UInt64 = 0
    private var publishedCount: UInt64 = 0
    private var presentedCount: UInt64 = 0
    private var coalescedCount: UInt64 = 0
    private var publishedDamageBytes: UInt64 = 0
    private var uploadedBytes: UInt64 = 0
    private var lastPublishedGeneration: UInt64 = 0
    private var lastPresentedGeneration: UInt64 = 0
    private var commitToPublishSamples: [UInt64] = []
    private var commitToPresentSamples: [UInt64] = []
    private var presentationTimestamps: [UInt64] = []
    private var publishedCommitTimestamps: [UInt64: UInt64] = [:]

    private static let sampleLimit = 120
    private static let activePresentationGapNanoseconds: UInt64 = 1_000_000_000

    var snapshot: Snapshot {
        lock.lock()
        let value = Snapshot(
            generation: generation,
            timestampNanoseconds: timestampNanoseconds
        )
        lock.unlock()
        return value
    }

    var diagnosticsSummary: String {
        lock.lock()
        let commits = commitCount
        let published = publishedCount
        let presented = presentedCount
        let coalesced = coalescedCount
        let damageKilobytes = publishedDamageBytes / 1024
        let uploadKilobytes = uploadedBytes / 1024
        let publishP95 = Self.percentileMilliseconds(commitToPublishSamples, percentile: 0.95)
        let presentP95 = Self.percentileMilliseconds(commitToPresentSamples, percentile: 0.95)
        let timestamps = presentationTimestamps
        lock.unlock()
        guard commits > 0 else { return "" }
        let intervals = max(0, timestamps.count - 1)
        let withinBudget = zip(timestamps, timestamps.dropFirst()).lazy.filter {
            $1 - $0 <= GuestDisplayTiming.frameBudgetNanoseconds
        }.count
        let fps: Double
        if let first = timestamps.first,
           let last = timestamps.last, last > first {
            fps = Double(intervals) * 1_000_000_000 /
                Double(last - first)
        } else {
            fps = 0
        }
        return " ui=c\(commits)/p\(published)/r\(presented)/d\(coalesced)" +
            "@\(String(format: "%.1f", fps))fps" +
            " budget\(GuestDisplayTiming.targetFPS)=\(withinBudget)/\(intervals)" +
            " c2p=\(String(format: "%.1f", publishP95))/" +
            "\(String(format: "%.1f", presentP95))ms" +
            " bytes=\(damageKilobytes)/\(uploadKilobytes)K"
    }

    func note(generation: UInt64) {
        lock.lock()
        var pending: [CheckedContinuation<Void, Never>] = []
        if generation > self.generation {
            commitCount &+= generation &- self.generation
            self.generation = generation
            timestampNanoseconds = DispatchTime.now().uptimeNanoseconds
            pending = Array(waiters.values)
            waiters.removeAll(keepingCapacity: true)
        }
        lock.unlock()

        for continuation in pending {
            continuation.resume()
        }
    }

    func wait(after observedGeneration: UInt64) async {
        let identifier = UUID()
        await withTaskCancellationHandler {
            await withCheckedContinuation { continuation in
                lock.lock()
                guard generation == observedGeneration, !Task.isCancelled else {
                    lock.unlock()
                    continuation.resume()
                    return
                }
                waiters[identifier] = continuation
                lock.unlock()
            }
        } onCancel: {
            resumeWaiter(identifier)
        }
    }

    func notePublished(
        metadata: VirtualFramebufferFrameMetadata,
        timestampNanoseconds: UInt64
    ) {
        lock.lock()
        guard metadata.generation > lastPublishedGeneration else {
            lock.unlock()
            return
        }
        lastPublishedGeneration = metadata.generation
        publishedCount &+= 1
        publishedDamageBytes &+= UInt64(metadata.damagedByteCount)
        publishedCommitTimestamps[metadata.generation] = metadata.commitTimestampNanoseconds
        if publishedCommitTimestamps.count > Self.sampleLimit {
            let staleGenerations = publishedCommitTimestamps.keys
                .sorted()
                .prefix(publishedCommitTimestamps.count - Self.sampleLimit)
            for staleGeneration in staleGenerations {
                publishedCommitTimestamps.removeValue(forKey: staleGeneration)
            }
        }
        if timestampNanoseconds >= metadata.commitTimestampNanoseconds {
            Self.append(
                timestampNanoseconds - metadata.commitTimestampNanoseconds,
                to: &commitToPublishSamples
            )
        }
        lock.unlock()
    }

    func notePresented(
        generation: UInt64,
        uploadedBytes frameUploadedBytes: Int,
        timestampNanoseconds: UInt64
    ) {
        lock.lock()
        guard generation > lastPresentedGeneration else {
            lock.unlock()
            return
        }
        if lastPresentedGeneration != 0,
           generation > lastPresentedGeneration &+ 1 {
            coalescedCount &+= generation &- lastPresentedGeneration &- 1
        }
        lastPresentedGeneration = generation
        presentedCount &+= 1
        uploadedBytes &+= UInt64(max(0, frameUploadedBytes))
        let commitTimestamp = publishedCommitTimestamps.removeValue(forKey: generation)
        publishedCommitTimestamps = publishedCommitTimestamps.filter { $0.key > generation }
        if let commitTimestamp,
           timestampNanoseconds >= commitTimestamp,
           timestampNanoseconds - commitTimestamp <= Self.activePresentationGapNanoseconds {
            Self.append(
                timestampNanoseconds - commitTimestamp,
                to: &commitToPresentSamples
            )
        }
        if let lastPresentation = presentationTimestamps.last,
           timestampNanoseconds <= lastPresentation ||
            timestampNanoseconds - lastPresentation > Self.activePresentationGapNanoseconds {
            presentationTimestamps.removeAll(keepingCapacity: true)
        }
        presentationTimestamps.append(timestampNanoseconds)
        if presentationTimestamps.count > Self.sampleLimit {
            presentationTimestamps.removeFirst(
                presentationTimestamps.count - Self.sampleLimit
            )
        }
        lock.unlock()
    }

    private func resumeWaiter(_ identifier: UUID) {
        lock.lock()
        let continuation = waiters.removeValue(forKey: identifier)
        lock.unlock()
        continuation?.resume()
    }

    private static func append(_ value: UInt64, to samples: inout [UInt64]) {
        samples.append(value)
        if samples.count > sampleLimit {
            samples.removeFirst(samples.count - sampleLimit)
        }
    }

    private static func percentileMilliseconds(
        _ samples: [UInt64],
        percentile: Double
    ) -> Double {
        guard !samples.isEmpty else { return 0 }
        let sorted = samples.sorted()
        let index = min(
            sorted.count - 1,
            Int((Double(sorted.count - 1) * percentile).rounded(.up))
        )
        return Double(sorted[index]) / 1_000_000
    }
}

private final class LockedByteBuffer: @unchecked Sendable {
    private static let maximumBufferedBytes = 256 * 1024

    private let lock = NSLock()
    private var bytes: [UInt8] = []

    init() {
        bytes.reserveCapacity(4 * 1024)
    }

    func append(_ byte: UInt8) {
        lock.lock()
        if bytes.count >= Self.maximumBufferedBytes {
            bytes.removeFirst(Self.maximumBufferedBytes / 2)
        }
        bytes.append(byte)
        lock.unlock()
    }

    func drain() -> [UInt8] {
        lock.lock()
        defer { lock.unlock() }

        var drained: [UInt8] = []
        swap(&drained, &bytes)
        return drained
    }
}

private final class UARTCoalescer: @unchecked Sendable {
    private static let maximumPendingBytes = 256 * 1024

    private let lock = NSLock()
    private let intervalNanoseconds: UInt64
    private let deliver: @Sendable ([UInt8]) async -> Void
    private var pendingBytes: [UInt8] = []
    private var deliveryScheduled = false
    private var cancelled = false

    init(
        intervalNanoseconds: UInt64,
        deliver: @escaping @Sendable ([UInt8]) async -> Void
    ) {
        self.intervalNanoseconds = intervalNanoseconds
        self.deliver = deliver
        pendingBytes.reserveCapacity(8 * 1024)
    }

    func append(_ bytes: [UInt8]) {
        guard !bytes.isEmpty else {
            return
        }

        var shouldSchedule = false
        lock.lock()
        if !cancelled {
            let overflow = pendingBytes.count + bytes.count - Self.maximumPendingBytes
            if overflow > 0 {
                pendingBytes.removeFirst(min(overflow, pendingBytes.count))
            }
            pendingBytes.append(contentsOf: bytes.suffix(Self.maximumPendingBytes))
            if !deliveryScheduled {
                deliveryScheduled = true
                shouldSchedule = true
            }
        }
        lock.unlock()

        if shouldSchedule {
            scheduleDeliveryLoop()
        }
    }

    func cancel() {
        lock.lock()
        cancelled = true
        pendingBytes.removeAll(keepingCapacity: false)
        lock.unlock()
    }

    private func scheduleDeliveryLoop() {
        Task.detached(priority: .utility) { [weak self] in
            guard let self else {
                return
            }

            while true {
                try? await Task.sleep(nanoseconds: self.intervalNanoseconds)
                guard let bytes = self.takeNextBatch() else {
                    return
                }
                if !bytes.isEmpty {
                    await self.deliver(bytes)
                }
            }
        }
    }

    private func takeNextBatch() -> [UInt8]? {
        lock.lock()
        defer { lock.unlock() }

        if cancelled {
            deliveryScheduled = false
            return nil
        }
        if pendingBytes.isEmpty {
            deliveryScheduled = false
            return nil
        }

        var bytes: [UInt8] = []
        swap(&bytes, &pendingBytes)
        return bytes
    }
}

struct LinuxHostReport {
    let guest: String
    let profile: String
    let backend: String
    let shellTarget: String
    let kernelArtifact: String
    let initrdArtifact: String
    let entryPoint: String
    let fdtAddress: String
    let fdtByteCount: Int
    let bootArguments: String
    let traceBlocker: String
    let canExecuteNow: Bool
    let nextBackendWork: [String]
}
