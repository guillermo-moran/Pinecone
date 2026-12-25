import ARM64VizNative

public enum InterpreterError: Error, Equatable {
    case invalidMemoryLayout
    case invalidMemoryRange(address: UInt64, count: Int)
    case misalignedCode(address: UInt64)
    case invalidState
    case invalidInstructionLimit
    case allocationFailed
}

/// A single ARM64 CPU with private, zero-initialized RAM. Serialize access to
/// each instance. Separate instances can run independently.
public final class Interpreter {
    public enum StopReason: Equatable, Sendable {
        case instructionLimit
        case halted
        case supervisorCall(UInt16)
        case breakpoint(UInt16)
        case waitForEvent
        case waitForInterrupt
        case instructionFetchFault(address: UInt64)
        case dataFault(address: UInt64)
        case unsupportedInstruction(UInt32)
    }

    public struct ExecutionResult: Equatable, Sendable {
        public let steps: Int
        public let reason: StopReason
    }

    // Keep the register file resident across slices. Host reads synchronize
    // once, and only a host edit requires a reload before the next run.
    private enum Registers { case host, native, synchronized }
    private var registers: Registers = .host
    private var hostState: CPUState
    private var hostFPCR: UInt64 = 0
    private var hostFPSR: UInt64 = 0

    public var state: CPUState {
        get {
            synchronizeRegisters()
            return hostState
        }
        _modify {
            synchronizeRegisters()
            registers = .host
            yield &hostState
        }
    }

    public var fpcr: UInt64 {
        get {
            synchronizeRegisters()
            return hostFPCR
        }
        set {
            synchronizeRegisters()
            hostFPCR = newValue
            registers = .host
        }
    }

    public var fpsr: UInt64 {
        get {
            synchronizeRegisters()
            return hostFPSR
        }
        set {
            synchronizeRegisters()
            hostFPSR = newValue
            registers = .host
        }
    }

    public var baseAddress: UInt64 { ram.base }
    public var memorySize: Int { ram.count }

    private let engine: NativeEngine
    private let ram: FlatMemory
    private let path: OpaquePointer

    /// Both the base and the positive size must be multiples of 4096 bytes.
    /// The initial program counter is the base address. All other registers are zero.
    public init(memorySize: Int, baseAddress: UInt64 = 0) throws {
        let engine = NativeEngine()
        guard engine.context != nil, let cache = engine.cache else {
            throw InterpreterError.allocationFailed
        }
        self.engine = engine
        self.hostState = CPUState(pc: baseAddress)
        self.ram = try FlatMemory(base: baseAddress, count: memorySize, cache: cache)
        self.path = try ram.makeFastPath()
    }

    deinit {
        avz_native_memory_fast_path_destroy(path)
    }

    /// Load little-endian A64 words without changing the program counter.
    public func load(_ instructions: [UInt32], at address: UInt64? = nil) throws {
        let start = address ?? baseAddress
        guard start % 4 == 0 else { throw InterpreterError.misalignedCode(address: start) }
        try instructions.withUnsafeBytes { try ram.write($0, at: start) }
    }

    public func readMemory(at address: UInt64, count: Int) throws -> [UInt8] {
        try ram.read(at: address, count: count)
    }

    public func writeMemory(_ bytes: [UInt8], at address: UInt64) throws {
        try bytes.withUnsafeBytes { try ram.write($0, at: address) }
    }

    public func step() throws -> ExecutionResult {
        try run(maxInstructions: 1)
    }

    /// HLT retires and sets state.halted. Traps, waits and faults leave PC at
    /// the unexecuted instruction so the host can handle it and resume.
    public func run(maxInstructions: Int) throws -> ExecutionResult {
        guard maxInstructions >= 0 else { throw InterpreterError.invalidInstructionLimit }
        if registers == .host {
            try hostState.validate()
        }
        if registers != .native && hostState.halted {
            return ExecutionResult(steps: 0, reason: .halted)
        }
        if maxInstructions == 0 { return ExecutionResult(steps: 0, reason: .instructionLimit) }

        if registers == .host {
            hostState.loadRegisters(into: engine.context, fpcr: hostFPCR, fpsr: hostFPSR)
        } else {
            // A budget stop can split a block. Never train a successor edge
            // across that boundary, even if the host leaves registers alone.
            avz_native_execution_context_reset_chain(engine.context)
        }
        registers = .native
        let result = try execute(maxInstructions: maxInstructions)
        // The block decoder reserves HLT for the host. If the engine left it
        // unexecuted, retire it here after synchronizing the register file.
        if result.reason == .halted && !state.halted {
            state.pc &+= 4
            state.halted = true
            return ExecutionResult(steps: result.steps + 1, reason: .halted)
        }
        return result
    }

    private func synchronizeRegisters() {
        guard registers == .native else { return }
        hostState.storeRegisters(from: engine.context, fpcr: &hostFPCR, fpsr: &hostFPSR)
        registers = .synchronized
    }

    private func execute(maxInstructions: Int) throws -> ExecutionResult {
        var steps = 0
        while steps < maxInstructions {
            let remaining = UInt64(maxInstructions - steps)
            let result = engine.run(
                key: AVZNativeBlockKey(), memory: path, initialStepLimit: remaining,
                maxSteps: remaining, maxBlocks: remaining, checkpointInterval: 1024,
                checkpoint: { _, _, _, _, _, _, left in left }, checkpointContext: nil,
                systemCallbacks: false
            )
            steps += Int(result.steps)
            if result.status == AVZ_NATIVE_STATUS_RESOURCE_FAILURE {
                throw InterpreterError.allocationFailed
            }
            if result.status == AVZ_NATIVE_STATUS_HALTED {
                return ExecutionResult(steps: steps, reason: .halted)
            }
            if steps == maxInstructions { break }
            if result.decode_status == AVZ_NATIVE_BLOCK_DECODE_FETCH_FAULT {
                let pc = avz_native_execution_context_pc(engine.context)
                return ExecutionResult(steps: steps, reason: .instructionFetchFault(address: pc))
            }
            var address: UInt64 = 0
            if avz_native_memory_fast_path_take_data_fault(path, &address) != 0 {
                return ExecutionResult(steps: steps, reason: .dataFault(address: address))
            }
            // Barriers and block revalidation can end a chain before the budget.
            if result.status != AVZ_NATIVE_STATUS_UNSUPPORTED && result.steps > 0 { continue }

            // Some callback exits carry no opcode. Read the unretired word
            // directly, including the valid zero encoding, for a precise stop.
            let pc = avz_native_execution_context_pc(engine.context)
            guard let word = ram.instruction(at: pc) else {
                return ExecutionResult(steps: steps, reason: .instructionFetchFault(address: pc))
            }
            return ExecutionResult(steps: steps, reason: Self.trap(for: word))
        }
        return ExecutionResult(steps: steps, reason: .instructionLimit)
    }

    private static func trap(for word: UInt32) -> StopReason {
        if word == 0xd503_205f { return .waitForEvent }
        if word == 0xd503_207f { return .waitForInterrupt }
        let immediate = UInt16(truncatingIfNeeded: word >> 5)
        switch word & 0xffe0_001f {
        case 0xd440_0000: return .halted
        case 0xd400_0001: return .supervisorCall(immediate)
        case 0xd420_0000: return .breakpoint(immediate)
        default: return .unsupportedInstruction(word)
        }
    }
}

private extension CPUState {
    func validate() throws {
        guard x.count == 31, v.count == 32 else { throw InterpreterError.invalidState }
        switch (exclusiveReservationAddress, exclusiveReservationSize, exclusiveReservationGeneration) {
        case (nil, nil, nil): break
        case let (address?, size?, _?):
            guard [1, 2, 4, 8, 16].contains(size), address % UInt64(size) == 0 else {
                throw InterpreterError.invalidState
            }
        default: throw InterpreterError.invalidState
        }
    }

    func loadRegisters(into context: OpaquePointer?, fpcr: UInt64, fpsr: UInt64) {
        withUnsafeTemporaryAllocation(of: UInt64.self, capacity: 64) { lanes in
            for i in v.indices {
                lanes[i] = v[i].low
                lanes[32 + i] = v[i].high
            }
            avz_native_execution_context_load_with_exclusive_generation(
                context, x, lanes.baseAddress, lanes.baseAddress! + 32, sp, pc, pstate, fpcr, fpsr,
                exclusiveReservationAddress ?? 0, exclusiveReservationGeneration ?? 0,
                UInt8(exclusiveReservationSize ?? 0), exclusiveReservationAddress == nil ? 0 : 1, 0
            )
        }
    }

    mutating func storeRegisters(from context: OpaquePointer?, fpcr: inout UInt64, fpsr: inout UInt64) {
        var address: UInt64 = 0, generation: UInt64 = 0
        var size: UInt8 = 0, valid: UInt8 = 0, stopped: UInt8 = 0
        withUnsafeTemporaryAllocation(of: UInt64.self, capacity: 64) { lanes in
            avz_native_execution_context_store_with_exclusive_generation(
                context, &x, lanes.baseAddress, lanes.baseAddress! + 32, &sp, &pc, &pstate, &fpcr, &fpsr,
                &address, &generation, &size, &valid, &stopped
            )
            for i in v.indices {
                v[i] = ARM64VectorRegister(low: lanes[i], high: lanes[32 + i])
            }
        }
        halted = stopped != 0
        exclusiveReservationAddress = valid != 0 ? address : nil
        exclusiveReservationGeneration = valid != 0 ? generation : nil
        exclusiveReservationSize = valid != 0 ? Int(size) : nil
    }
}
