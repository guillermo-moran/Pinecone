import ARM64Interpreter
import XCTest

final class InterpreterTests: XCTestCase {
    private let halt: UInt32 = 0xd440_0000
    private let increment: UInt32 = 0x9100_0400 // add x0, x0, #1

    func testSingleStepAndHaltAtNonzeroBase() throws {
        let cpu = try Interpreter(memorySize: 4096, baseAddress: 0x4000_0000)
        try cpu.load([0xd280_0520, increment, halt]) // mov x0, #41
        let first = try cpu.step()
        XCTAssertEqual(first.reason, .instructionLimit)
        XCTAssertEqual(first.steps, 1)
        XCTAssertEqual(cpu.state.pc, cpu.baseAddress + 4)
        XCTAssertEqual(cpu.state[register: 0], 41)
        let result = try cpu.run(maxInstructions: 100)
        XCTAssertEqual(result.reason, .halted)
        XCTAssertEqual(result.steps, 2)
        XCTAssertEqual(cpu.state[register: 0], 42)
        XCTAssertEqual(cpu.state.pc, cpu.baseAddress + 12)
        XCTAssertTrue(cpu.state.halted)
        XCTAssertEqual(try cpu.step().steps, 0)
    }

    func testLoopHonorsExactBudgetsAndResumes() throws {
        let cpu = try Interpreter(memorySize: 4096)
        try cpu.load([increment, 0x17ff_ffff]) // b -4
        XCTAssertEqual(try cpu.run(maxInstructions: 0).steps, 0)
        let result = try cpu.run(maxInstructions: 100_001)
        XCTAssertEqual(result.reason, .instructionLimit)
        XCTAssertEqual(result.steps, 100_001)
        XCTAssertEqual(cpu.state.pc, 4)
        XCTAssertEqual(cpu.state.x[0], 50_001)
        XCTAssertEqual(try cpu.run(maxInstructions: 3).steps, 3)
        XCTAssertEqual(cpu.state.pc, 0)
        XCTAssertEqual(cpu.state.x[0], 50_002)
    }

    func testMemoryCrossesPagesAndInstancesStayIsolated() throws {
        let cpu = try Interpreter(memorySize: 8192, baseAddress: 0x8000)
        let other = try Interpreter(memorySize: 8192, baseAddress: 0x8000)
        try cpu.load([0xf900_0020, 0xf940_0022, halt]) // str x0, [x1]; ldr x2, [x1]
        cpu.state.x[0] = 0x0807_0605_0403_0201
        cpu.state.x[1] = 0x8ffd
        XCTAssertEqual(try cpu.run(maxInstructions: 3).reason, .halted)
        XCTAssertEqual(cpu.state.x[2], cpu.state.x[0])
        XCTAssertEqual(try cpu.readMemory(at: 0x8ffd, count: 8), [1, 2, 3, 4, 5, 6, 7, 8])
        XCTAssertEqual(try other.readMemory(at: 0x8ffd, count: 8), [UInt8](repeating: 0, count: 8))
    }

    func testCodePatchInvalidatesHotLoop() throws {
        let cpu = try Interpreter(memorySize: 4096)
        try cpu.load([increment, 0x17ff_ffff])
        _ = try cpu.run(maxInstructions: 10_000)
        try cpu.writeMemory([0x00, 0x08, 0x00, 0x91], at: 0) // add x0, x0, #2
        XCTAssertEqual(try cpu.run(maxInstructions: 4).steps, 4)
        XCTAssertEqual(cpu.state.x[0], 5004)
        try cpu.load([halt])
        XCTAssertEqual(try cpu.step().reason, .halted)
    }

    func testGuestCanReplaceCachedCode() throws {
        let cpu = try Interpreter(memorySize: 8192)
        try cpu.load([increment, 0x17ff_ffff])
        _ = try cpu.run(maxInstructions: 1024)
        try cpu.load([0xb900_0022, 0xd61f_0020], at: 4096) // str w2, [x1]; br x1
        cpu.state.x[2] = UInt64(halt)
        cpu.state.pc = 4096
        let result = try cpu.run(maxInstructions: 100)
        XCTAssertEqual(result.reason, .halted)
        XCTAssertEqual(result.steps, 3)
        XCTAssertEqual(cpu.state.x[0], 512)
    }

    func testPreciseInstructionFaultsAndInvalidOpcode() throws {
        let cpu = try Interpreter(memorySize: 4096, baseAddress: 0x1000)
        try cpu.load([increment], at: 0x1ffc)
        cpu.state.pc = 0x1ffc
        let result = try cpu.run(maxInstructions: 10)
        XCTAssertEqual(result.steps, 1)
        XCTAssertEqual(result.reason, .instructionFetchFault(address: 0x2000))
        XCTAssertEqual(cpu.state.pc, 0x2000)
        cpu.state.pc = 0x1001
        XCTAssertEqual(try cpu.step().reason, .instructionFetchFault(address: 0x1001))
        cpu.state.pc = cpu.baseAddress
        try cpu.load([0xffff_ffff])
        XCTAssertEqual(try cpu.step().reason, .unsupportedInstruction(0xffff_ffff))
        XCTAssertEqual(cpu.state.pc, cpu.baseAddress)
    }

    func testIndirectBranchToMisalignedPCFaultsOnWarmPage() throws {
        let cpu = try Interpreter(memorySize: 4096)
        try cpu.load([0xd61f_0020, halt]) // br x1
        cpu.state.x[1] = 5
        let result = try cpu.run(maxInstructions: 8)
        XCTAssertEqual(result.reason, .instructionFetchFault(address: 5))
        XCTAssertEqual(result.steps, 1)
        XCTAssertEqual(cpu.state.pc, 5)
    }

    func testInvalidReadPreservesDestinationAndReportsGuestAddress() throws {
        let cpu = try Interpreter(memorySize: 4096, baseAddress: 0x4000)
        try cpu.load([0xf940_0022, halt]) // ldr x2, [x1]
        cpu.state.x[1] = 0x2000
        cpu.state.x[2] = 123
        let result = try cpu.run(maxInstructions: 8)
        XCTAssertEqual(result.reason, .dataFault(address: 0x2000))
        XCTAssertEqual(result.steps, 0)
        XCTAssertEqual(cpu.state.pc, 0x4000)
        XCTAssertEqual(cpu.state.x[2], 123)
    }

    func testSIMDAndFloatingPointStateSurviveStepping() throws {
        let cpu = try Interpreter(memorySize: 4096)
        try cpu.load([0x4e22_8420, halt]) // add v0.16b, v1.16b, v2.16b
        cpu.state.v[1] = ARM64VectorRegister(low: 0xff02, high: 0x0100)
        cpu.state.v[2] = ARM64VectorRegister(low: 0x0101, high: 0x0203)
        cpu.fpcr = 1 << 22
        cpu.fpsr = 1
        XCTAssertEqual(try cpu.step().reason, .instructionLimit)
        XCTAssertEqual(cpu.state.v[0], ARM64VectorRegister(low: 3, high: 0x0303))
        XCTAssertEqual(try cpu.step().reason, .halted)
        XCTAssertEqual(cpu.fpcr, 1 << 22)
        XCTAssertEqual(cpu.fpsr, 1)
    }

    func testFaultingStoreCanBeRetriedWithoutPartialWrites() throws {
        let cpu = try Interpreter(memorySize: 4096)
        try cpu.load([increment, 0xf900_0020, halt])
        cpu.state.x[1] = 4093
        let fault = try cpu.run(maxInstructions: 8)
        XCTAssertEqual(fault.reason, .dataFault(address: 4093))
        XCTAssertEqual(fault.steps, 1)
        XCTAssertEqual(cpu.state.pc, 4)
        XCTAssertEqual(try cpu.readMemory(at: 4093, count: 3), [0, 0, 0])
        cpu.state.x[1] = 256
        XCTAssertEqual(try cpu.run(maxInstructions: 2).reason, .halted)
        XCTAssertEqual(try cpu.readMemory(at: 256, count: 1), [1])
    }

    func testTrapsAreLeftForTheHost() throws {
        let cpu = try Interpreter(memorySize: 4096)
        let cases: [(UInt32, Interpreter.StopReason)] = [
            (0xd400_00e1, .supervisorCall(7)), (0xd420_00a0, .breakpoint(5)),
            (0xd503_205f, .waitForEvent), (0xd503_207f, .waitForInterrupt)
        ]
        try cpu.load(cases.map { $0.0 })
        for (index, entry) in cases.enumerated() {
            let result = try cpu.run(maxInstructions: 10)
            XCTAssertEqual(result.reason, entry.1)
            XCTAssertEqual(result.steps, 0)
            XCTAssertEqual(cpu.state.pc, UInt64(4 * index))
            cpu.state.pc += 4
        }
    }

    func testExclusiveMonitorSurvivesStepsAndDetectsHostWrites() throws {
        let cpu = try Interpreter(memorySize: 8192)
        try cpu.load([0xc85f_7c20, 0xc802_7c23]) // ldxr x0, [x1]; stxr w2, x3, [x1]
        cpu.state.x[1] = 4096
        cpu.state.x[3] = 42
        _ = try cpu.step()
        XCTAssertEqual(cpu.state.exclusiveReservationAddress, 4096)
        _ = try cpu.step()
        XCTAssertEqual(cpu.state.x[2], 0)
        XCTAssertEqual(try cpu.readMemory(at: 4096, count: 1), [42])
        cpu.state.pc = 0
        _ = try cpu.step()
        try cpu.writeMemory([77], at: 4096)
        _ = try cpu.step()
        XCTAssertEqual(cpu.state.x[2], 1)
        XCTAssertEqual(try cpu.readMemory(at: 4096, count: 1), [77])
    }

    func testFaultingVectorTransfersDoNotPublishAPrefixOrWriteBack() throws {
        let cpu = try Interpreter(memorySize: 8192)
        let cases: [(UInt32, Int)] = [
            (0x3c81_0420, 16), // str q0, [x1], #16
            (0xac81_0820, 32), // stp q0, q2, [x1], #32
            (0x4cdf_a020, 32), // ld1 {v0.16b, v1.16b}, [x1], #32
            (0x4c9f_a020, 32), // st1 {v0.16b, v1.16b}, [x1], #32
            (0x0dbf_8420, 16), // st2 {v0.d, v1.d}[0], [x1], #16
            (0x4c9f_8020, 32)  // st2 {v0.16b, v1.16b}, [x1], #32
        ]
        let guardBytes = [UInt8](repeating: 0x5a, count: 32)
        for (word, size) in cases {
            let address = UInt64(8192 - size + 8)
            try cpu.writeMemory(guardBytes, at: 8160)
            try cpu.load([word, halt])
            cpu.state = CPUState()
            cpu.state.x[1] = address
            cpu.state.v[0] = ARM64VectorRegister(low: 1, high: 2)
            let before = cpu.state
            let result = try cpu.run(maxInstructions: 4)
            XCTAssertEqual(result.steps, 0)
            XCTAssertEqual(result.reason, .dataFault(address: address))
            XCTAssertEqual(cpu.state, before)
            XCTAssertEqual(try cpu.readMemory(at: 8160, count: 32), guardBytes)

            // The same instruction is valid across an internal page boundary.
            cpu.state.x[1] = 4088
            XCTAssertEqual(try cpu.step().reason, .instructionLimit)
            XCTAssertEqual(cpu.state.x[1], 4088 + UInt64(size))
        }
    }

    func testAtomicFaultsReportAddressesAndCanBeRetried() throws {
        let cpu = try Interpreter(memorySize: 8192)
        let words: [UInt32] = [
            0xc85f_7c20, // ldxr x0, [x1]
            0xc87f_0820, // ldxp x0, x2, [x1]
            0xf820_0022, // ldadd x0, x2, [x1]
            0xc8a0_7c22  // cas x0, x2, [x1]
        ]
        for word in words {
            try cpu.load([increment, word, halt])
            for address: UInt64 in [4097, 8192] {
                cpu.state = CPUState()
                cpu.state.x[1] = address
                let result = try cpu.run(maxInstructions: 3)
                XCTAssertEqual(result.steps, 1)
                XCTAssertEqual(result.reason, .dataFault(address: address))
                XCTAssertEqual(cpu.state.pc, 4)
                XCTAssertEqual(cpu.state.x[0], 1)
                XCTAssertNil(cpu.state.exclusiveReservationAddress)
                cpu.state.x[1] = 4096
                XCTAssertEqual(try cpu.run(maxInstructions: 2).reason, .halted)
            }
        }
    }

    func testUnhandledSystemRegisterExitsKeepTheFaultingWord() throws {
        let cpu = try Interpreter(memorySize: 4096)
        for word: UInt32 in [0xd53b_d040, 0xd51b_d040, 0] {
            try cpu.load([increment, word])
            cpu.state = CPUState()
            let result = try cpu.run(maxInstructions: 10)
            XCTAssertEqual(result.reason, .unsupportedInstruction(word))
            XCTAssertEqual(result.steps, 1)
            XCTAssertEqual(cpu.state.pc, 4)
            XCTAssertEqual(try cpu.step().reason, .unsupportedInstruction(word))
        }
    }

    func testRegisterEditsAndSnapshotsAcrossSlices() throws {
        let cpu = try Interpreter(memorySize: 4096)
        try cpu.load([
            increment, 0xd51b_4403, // msr fpcr, x3
            0xd53b_4404,            // mrs x4, fpcr
            0xd51b_4425,            // msr fpsr, x5
            0xd53b_4426,            // mrs x6, fpsr
            increment, halt, increment
        ])
        cpu.state.x[3] = 1 << 22
        cpu.state.x[5] = 1
        let before = cpu.state
        _ = try cpu.step()
        _ = try cpu.step()
        XCTAssertEqual(cpu.fpcr, 1 << 22)
        cpu.fpcr = 1 << 23
        _ = try cpu.run(maxInstructions: 2)
        cpu.state.x[0] += 40
        XCTAssertEqual(cpu.fpsr, 1)
        cpu.fpsr = 2
        XCTAssertEqual(try cpu.run(maxInstructions: 5).reason, .halted)
        XCTAssertEqual(cpu.state.x[0], 42)
        XCTAssertEqual(cpu.state.x[4], 1 << 23)
        XCTAssertEqual(cpu.state.x[6], 2)
        XCTAssertEqual(before.x[0], 0)
        XCTAssertEqual(before.pc, 0)
        cpu.state.halted = false
        XCTAssertEqual(try cpu.step().steps, 1)
        XCTAssertEqual(cpu.state.x[0], 43)
    }

    func testRejectsIncompleteOrInvalidExclusiveReservations() throws {
        let cpu = try Interpreter(memorySize: 4096)
        cpu.state.exclusiveReservationAddress = 16
        XCTAssertThrowsError(try cpu.step())
        cpu.state.exclusiveReservationGeneration = 1
        for size in [-1, 0, 3, 255, 256] {
            cpu.state.exclusiveReservationSize = size
            XCTAssertThrowsError(try cpu.step())
        }
        cpu.state.exclusiveReservationSize = 8
        cpu.state.exclusiveReservationAddress = 17
        XCTAssertThrowsError(try cpu.step())
    }

    func testRejectsInvalidInputsBeforeCallingNativeEngine() throws {
        XCTAssertThrowsError(try Interpreter(memorySize: 0))
        XCTAssertThrowsError(try Interpreter(memorySize: 4097))
        XCTAssertThrowsError(try Interpreter(memorySize: 4096, baseAddress: 1))
        XCTAssertThrowsError(try Interpreter(memorySize: 8192, baseAddress: .max - 4095))
        let cpu = try Interpreter(memorySize: 4096)
        XCTAssertThrowsError(try cpu.load([halt], at: 2))
        XCTAssertThrowsError(try cpu.run(maxInstructions: -1))
        XCTAssertThrowsError(try cpu.readMemory(at: .max, count: 4))
        XCTAssertThrowsError(try cpu.readMemory(at: 0, count: -1))
        XCTAssertThrowsError(try cpu.writeMemory([1, 2], at: 4095))
        XCTAssertEqual(try cpu.readMemory(at: 4095, count: 1), [0])
        cpu.state.x.removeLast()
        XCTAssertThrowsError(try cpu.step())
        cpu.state = CPUState()
        cpu.state.v.removeLast()
        XCTAssertThrowsError(try cpu.step())
    }
}
