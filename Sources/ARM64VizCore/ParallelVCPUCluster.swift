import Foundation
import ARM64Interpreter
import ARM64VizNative

final class ParallelVCPUClock: @unchecked Sendable {
    private let initialTicksPerHostSecond: UInt64
    private var ticksPerHostSecond: UInt64
    private let lock = NSLock()
    private var clock = AVZNativeCounterClock()

    init(ticksPerHostSecond: UInt32 = 24_000_000) {
        precondition(ticksPerHostSecond > 0)
        self.initialTicksPerHostSecond = UInt64(ticksPerHostSecond)
        self.ticksPerHostSecond = UInt64(ticksPerHostSecond)
        precondition(
            avz_native_counter_clock_initialize(
                &clock,
                0,
                ticksPerHostSecond
            ) != 0
        )
    }

    func reset() {
        lock.lock()
        ticksPerHostSecond = initialTicksPerHostSecond
        precondition(
            avz_native_counter_clock_initialize(
                &clock,
                0,
                UInt32(ticksPerHostSecond)
            ) != 0
        )
        lock.unlock()
    }

    func setTicksPerHostSecond(_ rate: UInt32) {
        guard rate > 0 else { return }
        lock.lock()
        rebase(rate: rate, paused: clock.numerator == 0)
        lock.unlock()
    }

    // Called with all vCPUs stopped. A zero timebase numerator holds both
    // native and Swift readers at the same anchor without changing CNTFRQ.
    func setPaused(_ paused: Bool) {
        lock.lock()
        defer { lock.unlock() }
        guard paused != (clock.numerator == 0) else { return }
        rebase(rate: clock.frequency, paused: paused)
    }

    private func rebase(rate: UInt32, paused: Bool) {
        let ticks = avz_native_counter_clock_read(&clock)
        ticksPerHostSecond = UInt64(rate)
        precondition(avz_native_counter_clock_initialize(&clock, ticks, rate) != 0)
        if paused { clock.numerator = 0 }
    }

    func synchronize(_ registers: inout ARM64SystemRegisterBank) {
        lock.lock()
        let ticks = avz_native_counter_clock_read(&clock)
        lock.unlock()
        registers.synchronizeCounterTicks(ticks)
    }

    var nativeConfiguration: AVZNativeCounterClock {
        lock.lock()
        defer { lock.unlock() }
        return clock
    }

    var currentTicks: UInt64 {
        lock.lock()
        let ticks = avz_native_counter_clock_read(&clock)
        lock.unlock()
        return ticks
    }

    func nanosecondsUntil(deadlineTicks: UInt64) -> UInt64 {
        lock.lock()
        let current = avz_native_counter_clock_read(&clock)
        let rate = ticksPerHostSecond
        lock.unlock()

        guard deadlineTicks > current else { return 0 }
        let delta = deadlineTicks &- current
        let wholeSeconds = delta / rate
        let remainingTicks = delta % rate
        let maximumWholeSeconds = UInt64.max / 1_000_000_000
        guard wholeSeconds <= maximumWholeSeconds else { return UInt64.max }
        let wholeNanoseconds = wholeSeconds * 1_000_000_000
        let fractionalNumerator = remainingTicks * 1_000_000_000
        let fractionalNanoseconds = fractionalNumerator / rate +
            (fractionalNumerator % rate == 0 ? 0 : 1)
        let result = wholeNanoseconds.addingReportingOverflow(fractionalNanoseconds)
        return result.overflow ? UInt64.max : result.partialValue
    }

}

public final class ParallelVCPUCluster: @unchecked Sendable {
    private final class SecondaryWorker: ARM64CoreWorker, @unchecked Sendable {
        let id: Int
        let vm: VirtualMachine
        fileprivate let condition = NSCondition()
        private var lastProfileTimestamp = DispatchTime.now().uptimeNanoseconds
        private var shouldStop = false
        fileprivate var executing = false
        fileprivate var paused = false
        private var state: VirtualCPUArchitecturalState
        private var failureDescription: String?
        private var executedSteps: UInt64 = 0
        private var nativeSteps: UInt64 = 0
        private var fallbackSteps: UInt64 = 0
        fileprivate var hotPCProfile: [[String: String]] = []
        private let failureWakeHandler: @Sendable () -> Void
        private var load = VCPULoad()
        fileprivate var responsive = false
        let scheduling: VCPUScheduling
        fileprivate var runStepBudget = 262_144
        fileprivate var continuousExecutionPacing = false
        fileprivate var cacheSavePending = false
        private var latestHostWakeNanoseconds: UInt64?
        private let executionPacer = HostExecutionPacer()
        fileprivate var requestedWallClockRunBudgetNanoseconds: UInt64?
        fileprivate var requestedNativeCheckpointBlockInterval: UInt64

        init(
            id: Int,
            scheduling: VCPUScheduling,
            vm: VirtualMachine,
            failureWakeHandler: @escaping @Sendable () -> Void
        ) {
            self.id = id
            self.scheduling = scheduling
            self.vm = vm
            self.failureWakeHandler = failureWakeHandler
            self.state = vm.externalVirtualCPUStateSnapshot()
            self.requestedWallClockRunBudgetNanoseconds =
                vm.wallClockRunBudgetNanoseconds
            self.requestedNativeCheckpointBlockInterval =
                vm.nativeCheckpointBlockInterval
        }

        func activate(entryPoint: GuestAddress, context: UInt64, counterTicks: UInt64) -> Bool {
            condition.lock()
            guard !shouldStop,
                  state.lifecycle == .offline || state.lifecycle == .halted else {
                condition.unlock()
                return false
            }
            var registers = ARM64SystemRegisterBank()
            registers.reset(
                mpidr: 0x8000_0000 | UInt64(id),
                counterTicks: counterTicks
            )
            var cpu = CPUState(pc: entryPoint, pstate: ARM64PState.el1hMasked)
            cpu.x[0] = context
            let architecture = VirtualCPUArchitecturalState(
                id: id,
                cpu: cpu,
                systemRegisters: registers,
                lifecycle: .runnable
            )
            vm.installExternalVirtualCPUState(architecture)
            state = architecture
            load = VCPULoad()
            failureDescription = nil
            condition.signal()
            condition.unlock()
            return true
        }

        func reset(counterTicks: UInt64) {
            condition.lock()
            var registers = ARM64SystemRegisterBank()
            registers.reset(
                mpidr: 0x8000_0000 | UInt64(id),
                counterTicks: counterTicks
            )
            let architecture = VirtualCPUArchitecturalState(
                id: id,
                cpu: CPUState(),
                systemRegisters: registers,
                lifecycle: .offline
            )
            vm.installExternalVirtualCPUState(architecture)
            state = architecture
            failureDescription = nil
            load = VCPULoad()
            executedSteps = 0
            nativeSteps = 0
            fallbackSteps = 0
            hotPCProfile = []
            condition.signal()
            condition.unlock()
        }

        func willStop() {
            shouldStop = true
        }

        func didStop() {
            let finalProfile = hotPCSnapshot()
            condition.withLock { hotPCProfile = finalProfile }
        }

        var snapshot: VirtualCPUArchitecturalState {
            condition.lock()
            let value = state
            condition.unlock()
            return value
        }

        func signal(interactionAt timestamp: UInt64? = nil) {
            condition.lock()
            if let timestamp { latestHostWakeNanoseconds = timestamp }
            condition.signal()
            condition.unlock()
        }

        var busyAndRunnable: Bool {
            condition.withLock {
                (executing || state.lifecycle == .runnable) &&
                    load.canBatch(at: DispatchTime.now().uptimeNanoseconds, responsive: responsive)
            }
        }

        // Under condition. An IRQ that arrived while paused must not be
        // lost. Timed sleepers must recompute their rebased host deadline.
        var needsResume: Bool {
            if cacheSavePending || state.lifecycle == .runnable { return true }
            guard state.lifecycle == .waitingForInterrupt else { return false }
            return state.systemRegisters.nextUnmaskedTimerDeadline != nil ||
                vm.interruptController.peekPending(targetVCPU: id) != nil
        }

        // The last published state can still say WFI while the worker is
        // handling the interrupt that woke it. Only inspect its snapshot.
        var canProgress: Bool {
            condition.lock()
            defer { condition.unlock() }
            guard !shouldStop else { return false }
            if executing { return true }
            switch state.lifecycle {
            case .runnable: return true
            case .waitingForInterrupt:
                return state.systemRegisters.nextUnmaskedTimerDeadline != nil ||
                    vm.interruptController.peekPending(targetVCPU: id) != nil
            case .offline, .halted: return false
            }
        }

        var diagnostics: (
            steps: UInt64,
            nativeSteps: UInt64,
            fallbackSteps: UInt64,
            failure: String?
        ) {
            condition.lock()
            let value = (
                executedSteps,
                nativeSteps,
                fallbackSteps,
                failureDescription
            )
            condition.unlock()
            return value
        }

        // Read the execution context on its owning worker. Publish only the
        // latest snapshot, including a final sample for short guest runs.
        private func hotPCSnapshot() -> [[String: String]] {
            guard let backend = vm.backend as? SoftwareARM64Backend else { return [] }
            return backend.nativeHotPCSnapshot(limit: 32).map {
                ["vcpu": String(id), "pc": "0x" + String($0.pc, radix: 16),
                 "samples": String($0.samples), "lr": "0x" + String($0.linkRegister, radix: 16),
                 "instructions": $0.instructions.map { String(format: "%08x", $0) }.joined(separator: " ")]
            }
        }

        // Pinecone64 holds condition through this decision and the transition
        // to sleep. A timer change or targeted IRQ always rechecks readiness.
        func nextAction() -> ARM64CoreAction {
            if paused { return .park }
            if cacheSavePending {
                cacheSavePending = false
                return .run { [self] in
                    (vm.backend as? SoftwareARM64Backend)?.saveACECache()
                }
            }
            if state.lifecycle != .runnable {
                guard state.lifecycle == .waitingForInterrupt,
                      let delay = vm.hostTimerWaitNanoseconds else { return .park }
                if delay > 0 { return .wait(nanoseconds: delay) }
            }
            executing = true
            let batch = scheduling == .adaptive && load.canBatch(
                at: DispatchTime.now().uptimeNanoseconds,
                responsive: responsive || continuousExecutionPacing)
            let maxSteps = batch ? max(runStepBudget, 1_048_576) : runStepBudget
            let wallClockRunBudgetNanoseconds = requestedWallClockRunBudgetNanoseconds
            let nativeCheckpointBlockInterval = batch && (requestedWallClockRunBudgetNanoseconds ?? 0) >= 10_000_000
                ? max(requestedNativeCheckpointBlockInterval, 8_192) : requestedNativeCheckpointBlockInterval
            return .run { [self] in
                do {
                    let runStarted = DispatchTime.now().uptimeNanoseconds
                    vm.wallClockRunBudgetNanoseconds =
                        wallClockRunBudgetNanoseconds
                    vm.nativeCheckpointBlockInterval =
                        nativeCheckpointBlockInterval
                    let result = try vm.run(maxSteps: maxSteps)
                    let currentState = vm.externalVirtualCPUStateSnapshot()
                    let totals = (vm.backend as? SoftwareARM64Backend)?
                        .executionTotals()
                    var profile: [[String: String]]?
                    let now = DispatchTime.now().uptimeNanoseconds
                    if now &- lastProfileTimestamp >= 1_000_000_000 {
                        lastProfileTimestamp = now
                        profile = hotPCSnapshot()
                    }
                    condition.lock()
                    executing = false
                    if paused { condition.broadcast() }
                    if let profile { hotPCProfile = profile }
                    if scheduling == .adaptive {
                        load.record(from: runStarted, to: now, steps: result.steps)
                    }
                    executedSteps &+= UInt64(max(0, result.steps))
                    nativeSteps = UInt64(max(0, totals?.nativeSteps ?? 0))
                    fallbackSteps = UInt64(max(0, totals?.fallbackSteps ?? 0))
                    state = currentState
                    if case .halted = result.stopReason {
                        state.lifecycle = .halted
                    }
                    if continuousExecutionPacing && state.lifecycle == .runnable && !shouldStop {
                        let pacing = executionPacer.delayNanoseconds(
                            afterRunDuration: now &- runStarted,
                            nowNanoseconds: now,
                            latestInteractionNanoseconds: latestHostWakeNanoseconds)
                        // No other thread advances this CPU's timer interrupts.
                        let delay = min(pacing, vm.hostTimerWaitNanoseconds ?? pacing)
                        if delay > 0 {
                            // Use the same condition as IRQ/input delivery: a
                            // wake cannot be lost between checking and sleeping.
                            _ = condition.wait(until: Date(timeIntervalSinceNow:
                                Double(delay) / 1_000_000_000))
                        }
                    }
                    condition.unlock()
                } catch {
                    condition.lock()
                    executing = false
                    if paused { condition.broadcast() }
                    failureDescription = String(describing: error)
                    state = vm.externalVirtualCPUStateSnapshot()
                    state.lifecycle = .halted
                    condition.unlock()
                    failureWakeHandler()
                }
            }
        }
    }

    public let primary: VirtualMachine
    private let clock: ParallelVCPUClock
    private let initialActiveCounterTicksPerHostSecond: UInt32
    private var activeCounterTicksPerHostSecond: UInt32
    private let condition = NSCondition()
    private var workers: [SecondaryWorker] = []
    private var coreCluster: ARM64CoreCluster?
    private var stopped = false
    private var stoppedACEStatistics: [Int: ARM64BackendPerformanceSnapshot.ACE] = [:]

    public var secondaryACEStatistics: [Int: ARM64BackendPerformanceSnapshot.ACE] {
        condition.lock()
        defer { condition.unlock() }
        return stoppedACEStatistics
    }
    private var hostWakeHandler: (@Sendable () -> Void)?

    public var secondaryHotPCProfile: [[String: String]] {
        workers.flatMap { worker in
            worker.condition.withLock { worker.hotPCProfile }
        }
    }

    public let scheduling: VCPUScheduling
    private var primaryLoad = VCPULoad()

    /// Called by the primary owner only, between slices.
    public var batchPrimary: Bool {
        scheduling == .adaptive && primaryLoad.canBatch(at: DispatchTime.now().uptimeNanoseconds, responsive: false)
    }

    /// The synchronous Pi host must join workers before touching devices.
    /// When core zero sleeps, let busy workers finish a slice before the next
    /// join. Timer deadlines and targeted interrupts still wake the primary.
    public var hasBusySecondary: Bool {
        scheduling == .adaptive && workers.contains(where: { $0.busyAndRunnable })
    }

    public func runPrimary(maxSteps: Int, responsive: Bool) throws -> RunResult {
        guard scheduling == .adaptive else { return try primary.run(maxSteps: maxSteps) }
        let start = DispatchTime.now().uptimeNanoseconds
        let original = primary.nativeCheckpointBlockInterval
        if primaryLoad.canBatch(at: start, responsive: responsive) {
            primary.nativeCheckpointBlockInterval = max(original, 8_192)
        }
        defer { primary.nativeCheckpointBlockInterval = original }
        let result = try primary.run(maxSteps: maxSteps)
        primaryLoad.record(from: start, to: DispatchTime.now().uptimeNanoseconds, steps: result.steps)
        return result
    }

    public init(
        primary: VirtualMachine,
        scheduling: VCPUScheduling = .fixed,
        counterTicksPerHostSecond: UInt32 = 24_000_000,
        activeCounterTicksPerHostSecond: UInt32 = 24_000_000
    ) {
        precondition(primary.virtualCPUCount > 1)
        self.primary = primary
        self.scheduling = scheduling
        self.activeCounterTicksPerHostSecond =
            activeCounterTicksPerHostSecond
        self.initialActiveCounterTicksPerHostSecond = activeCounterTicksPerHostSecond
        self.clock = ParallelVCPUClock(
            ticksPerHostSecond: counterTicksPerHostSecond
        )
        self.workers = (1..<primary.virtualCPUCount).map { id in
            let backend = SoftwareARM64Backend(virtualCPUIndex: id)
            backend.enableBasicBlockExecution = true
            backend.fallbackInterpreterPolicy = .nativeOnly
            let vm = VirtualMachine(
                memory: primary.memory,
                mmio: primary.mmio,
                interruptController: primary.interruptController,
                backend: backend,
                virtualCPUCount: primary.virtualCPUCount
            )
            vm.timerCyclesPerInstruction = primary.timerCyclesPerInstruction
            vm.wallClockRunBudgetNanoseconds = primary.wallClockRunBudgetNanoseconds
            vm.nativeCheckpointBlockInterval = primary.nativeCheckpointBlockInterval
            vm.hostPreemptionGenerationProvider = primary.hostPreemptionGenerationProvider
            vm.systemResetHandler = primary.systemResetHandler
            vm.exceptionStormThreshold = 0
            vm.systemRegisterTraceCapacity = 0
            vm.systemRegisterReadTraceCapacity = 0
            vm.disableInstructionTrace()
            vm.enableMMIOTrace(capacity: 0)
            vm.configureExternalParallelExecution(vcpuID: id, clock: clock)
            return SecondaryWorker(id: id, scheduling: scheduling, vm: vm) { [weak self] in
                self?.wakePrimary()
            }
        }

        primary.configureExternalParallelExecution(
            vcpuID: 0,
            clock: clock,
            stateProvider: { [weak self] in
                self?.states ?? []
            },
            cpuStartHandler: { [weak self] id, entryPoint, context in
                self?.startVirtualCPU(id: id, entryPoint: entryPoint, context: context) ?? false
            },
            resetHandler: { [weak self] _ in
                self?.resetSecondaries()
            }
        )
        (primary.interruptController as? SimpleInterruptController)?
            .setTargetedWakeHandler { [weak self] mask in self?.signalInterrupt(targets: mask) }
        coreCluster = ARM64CoreCluster(secondaries: workers)
    }

    deinit {
        stop()
    }

    public var states: [VirtualCPUArchitecturalState] {
        [primary.externalVirtualCPUStateSnapshot()] + workers.map(\.snapshot)
    }

    public var diagnosticsSummary: String {
        let diagnostics = workers.map(\.diagnostics)
        let steps = diagnostics.reduce(UInt64(0)) { $0 &+ $1.steps }
        let nativeSteps = diagnostics.reduce(UInt64(0)) {
            $0 &+ $1.nativeSteps
        }
        let fallbackSteps = diagnostics.reduce(UInt64(0)) {
            $0 &+ $1.fallbackSteps
        }
        let failures = diagnostics.compactMap(\.failure)
        return " smp=parallel/\(primary.virtualCPUCount) secondary=\(steps)" +
            " secondary-native=\(nativeSteps)" +
            " secondary-fallback=\(fallbackSteps)" +
            (failures.isEmpty ? "" : " smp-error=\(failures.joined(separator: ","))")
    }

    public var secondaryExecutedSteps: UInt64 {
        workers.reduce(UInt64(0)) { $0 &+ $1.diagnostics.steps }
    }

    public func checkForFailure() throws {
        for worker in workers {
            if let failure = worker.diagnostics.failure {
                throw VMError.deviceError("vCPU \(worker.id) failed: \(failure)")
            }
        }
    }

    public var secondaryExecutionTotals: (
        nativeSteps: UInt64,
        fallbackSteps: UInt64
    ) {
        workers.reduce(into: (nativeSteps: UInt64(0), fallbackSteps: UInt64(0))) {
            totals, worker in
            let diagnostics = worker.diagnostics
            totals.nativeSteps &+= diagnostics.nativeSteps
            totals.fallbackSteps &+= diagnostics.fallbackSteps
        }
    }

    // UI input resets the pacing grace period. Guest timer ticks and IPIs
    // interrupt a wait on their target only and do not extend that period.
    public func signal() {
        let now = DispatchTime.now().uptimeNanoseconds
        for worker in workers { worker.signal(interactionAt: now) }
        wakePrimary()
    }

    private func signalInterrupt(targets: UInt8) {
        if targets & 1 != 0 { wakePrimary() }
        for worker in workers where targets & (1 << worker.id) != 0 {
            worker.signal()
        }
    }

    private func wakePrimary() {
        condition.lock()
        let wakeHandler = hostWakeHandler
        condition.signal()
        condition.unlock()
        wakeHandler?()
    }

    public func setHostWakeHandler(_ handler: (@Sendable () -> Void)?) {
        condition.lock()
        hostWakeHandler = handler
        condition.unlock()
    }

    /// Called by the synchronous primary run loop after WFI. Return false
    /// when the guest is quiescent and no CPU can produce a wakeup.
    public func waitForPrimaryInterrupt(maximumNanoseconds: UInt64) -> Bool {
        condition.lock()
        defer { condition.unlock() }
        guard !stopped else { return false }
        // A publisher takes this same lock after publishing its IRQ. It
        // cannot signal between the level check and the atomic wait.
        let timer = primary.hostTimerWaitNanoseconds
        if timer == nil && !workers.contains(where: { $0.canProgress }) {
            // The last worker may have sent an IPI just before halting.
            return primary.interruptController.peekPending(targetVCPU: 0) != nil
        }
        let delay = min(timer ?? maximumNanoseconds, maximumNanoseconds)
        if delay > 0 {
            _ = condition.wait(until: Date(timeIntervalSinceNow: Double(delay) / 1_000_000_000))
        }
        return !stopped
    }

    /// Change host-time dilation without changing architectural CNTFRQ or
    /// jumping the counter. Each vCPU takes the new epoch at its next native
    /// burst. Wake timer sleepers so they recalculate deadlines at the new rate.
    public func setCounterTicksPerHostSecond(_ rate: UInt32) {
        guard rate > 0 else { return }
        condition.lock()
        activeCounterTicksPerHostSecond = rate
        clock.setTicksPerHostSecond(rate)
        condition.unlock()
        workers.forEach { $0.signal() }
        wakePrimary()
    }

    /// Only call between primary runs with secondary workers paused.
    public func setCounterPaused(_ paused: Bool) {
        clock.setPaused(paused)
    }

    public var counterTicksPerHostSecond: UInt32 {
        clock.nativeConfiguration.frequency
    }

    public func configureExecution(
        timerCyclesPerInstruction: UInt64,
        wallClockRunBudgetNanoseconds: UInt64?,
        nativeCheckpointBlockInterval: UInt64,
        hostPreemptionGenerationProvider: (@Sendable () -> UInt64)?,
        fallbackInterpreterPolicy: ARM64FallbackInterpreterPolicy
    ) {
        for worker in workers {
            worker.condition.withLock {
                if scheduling == .adaptive {
                    // The worker installs its requested limits before every run.
                    worker.requestedWallClockRunBudgetNanoseconds = wallClockRunBudgetNanoseconds
                    worker.requestedNativeCheckpointBlockInterval = max(1, nativeCheckpointBlockInterval)
                }
                worker.vm.timerCyclesPerInstruction = timerCyclesPerInstruction
                worker.vm.wallClockRunBudgetNanoseconds = wallClockRunBudgetNanoseconds
                worker.vm.nativeCheckpointBlockInterval = max(1, nativeCheckpointBlockInterval)
                worker.vm.hostPreemptionGenerationProvider = hostPreemptionGenerationProvider
                if let backend = worker.vm.backend as? SoftwareARM64Backend {
                    backend.enableBasicBlockExecution = true
                    backend.fallbackInterpreterPolicy = fallbackInterpreterPolicy
                }
            }
        }
    }

    public func configureRunBudget(
        wallClockRunBudgetNanoseconds: UInt64?,
        nativeCheckpointBlockInterval: UInt64,
        secondaryRunStepBudget: Int = 262_144,
        responsive: Bool = false
    ) {
        for worker in workers {
            worker.condition.withLock {
                worker.requestedWallClockRunBudgetNanoseconds =
                    wallClockRunBudgetNanoseconds
                worker.requestedNativeCheckpointBlockInterval = max(
                    1, nativeCheckpointBlockInterval)
                worker.runStepBudget = max(1, secondaryRunStepBudget)
                worker.responsive = responsive
                worker.condition.signal()
            }
        }
    }

    /// Take snapshots on the owning threads without waking a guest from WFI.
    public func requestSecondaryCacheSave() {
        for worker in workers {
            worker.condition.withLock {
                worker.cacheSavePending = true
                worker.condition.signal()
            }
        }
    }

    public func setContinuousExecutionPacing(enabled: Bool) {
        for worker in workers {
            worker.condition.withLock {
                if worker.continuousExecutionPacing != enabled {
                    worker.continuousExecutionPacing = enabled
                    worker.condition.signal()
                }
            }
        }
    }

    /// Call from the primary owner between runs. Wait for any in-flight
    /// secondary slices before the host inspects devices or replaces RAM.
    public func setSecondariesPaused(_ paused: Bool, preempt: HostPreemptionSignal? = nil) {
        var inFlight = false
        for worker in workers {
            worker.condition.withLock {
                worker.paused = paused
                if paused {
                    inFlight = inFlight || worker.executing
                } else if scheduling == .fixed || worker.needsResume {
                    worker.condition.signal()
                }
            }
        }
        if paused {
            // Interrupt a long background slice at its next safe checkpoint.
            // Always join the workers before exposing a device or RAM snapshot.
            if inFlight && scheduling == .adaptive { preempt?.signal() }
            for worker in workers {
                worker.condition.withLock {
                    while worker.executing { worker.condition.wait() }
                }
            }
        }
    }

    public func stop() {
        condition.lock()
        guard !stopped else {
            condition.unlock()
            return
        }
        stopped = true
        condition.signal()
        condition.unlock()
        (primary.interruptController as? SimpleInterruptController)?
            .setTargetedWakeHandler(nil)
        coreCluster?.stop()
        var statistics: [Int: ARM64BackendPerformanceSnapshot.ACE] = [:]
        for worker in workers {
            if let backend = worker.vm.backend as? SoftwareARM64Backend {
                statistics[worker.id] = backend.performanceSnapshot().ace
                backend.saveACECache()
            }
        }
        condition.lock()
        stoppedACEStatistics = statistics
        condition.unlock()
    }

    private func startVirtualCPU(
        id: Int,
        entryPoint: GuestAddress,
        context: UInt64
    ) -> Bool {
        guard let worker = workers.first(where: { $0.id == id }) else {
            return false
        }
        condition.lock()
        clock.setTicksPerHostSecond(activeCounterTicksPerHostSecond)
        condition.unlock()
        // A secondary coming online can switch the shared clock rate.
        // Existing sleepers must recompute their host deadlines.
        for other in workers where other.id != id { other.signal() }
        return worker.activate(
            entryPoint: entryPoint,
            context: context,
            counterTicks: clock.currentTicks
        )
    }

    private func resetSecondaries() {
        condition.lock()
        primaryLoad = VCPULoad()
        activeCounterTicksPerHostSecond = initialActiveCounterTicksPerHostSecond
        clock.reset()
        condition.unlock()
        workers.forEach { $0.reset(counterTicks: 0) }
    }
}
