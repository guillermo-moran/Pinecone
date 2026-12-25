import Foundation
import XCTest
@testable import ARM64VizCore

final class ACEPersistenceTests: XCTestCase {
    private func makeCacheDirectory() throws -> URL {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent(UUID().uuidString, isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: false)
        addTeardownBlock { try FileManager.default.removeItem(at: directory) }
        return directory
    }

    private func runLoop(_ backend: SoftwareARM64Backend, iterations: Int) throws -> ARM64BackendPerformanceSnapshot.ACE {
        let machine = try MachineFactory.makeResearchMachine(backend: backend)
        let entry = ARM64VizMachineLayout.toyEntryPoint
        let words: [UInt32] = [
            0x1400_0001,             // split into two blocks to exercise chain dispatch
            0xd282_4680, 0xf2aa_cf00, // movz/movk x0
            0x9100_0400, 0x9100_0402, // add x0,x0,#1 and add x2,x0,#1
            0x17ff_fffb              // b start
        ]
        try machine.vm.loadBinary(words.flatMap { word in
            withUnsafeBytes(of: word.littleEndian) { Array($0) }
        }, at: entry)
        // Alpine enters cached native chains after it enables virtual memory.
        let root = ARM64VizMachineLayout.ramBase + 0x1000
        for level in 0..<3 {
            let table = root + UInt64(level) * 0x1000
            try machine.vm.memory.write64((table + 0x1000) | 3, at: table)
        }
        try machine.vm.memory.write64(entry | 0x403, at: root + 0x3008)
        machine.vm.reset(entryPoint: 0x1000)
        machine.vm.writeSystemRegister(ARM64SystemRegister.ttbr0EL1, value: root)
        machine.vm.writeSystemRegister(ARM64SystemRegister.tcrEL1, value: 16)
        machine.vm.writeSystemRegister(ARM64SystemRegister.sctlrEL1, value: 1)
        machine.vm.cpu.pstate = ARM64PState.el1h
        machine.vm.systemRegisterTraceCapacity = 0
        machine.vm.systemRegisterReadTraceCapacity = 0
        machine.vm.timerCyclesPerInstruction = 0
        machine.vm.nativeCheckpointBlockInterval = 4_096
        let steps = iterations * words.count
        XCTAssertEqual(try machine.vm.run(maxSteps: steps).steps, steps)
        XCTAssertEqual(machine.vm.cpu.x[2], 0x5678_1236)
        XCTAssertEqual(backend.swiftFallbackSingleInstructionSteps, 0)
        XCTAssertEqual(backend.nativePageTableFaults, 0)
        return try XCTUnwrap(backend.performanceSnapshot().ace)
    }

    func testAutomaticPlansAreRestoredByTheirOwningCPU() throws {
        let directory = try makeCacheDirectory()
        for cpu in [0, 1] {
            let cold = SoftwareARM64Backend(virtualCPUIndex: cpu, cacheDirectory: directory)
            XCTAssertTrue(cold.aceEnabled)
            let stats = try runLoop(cold, iterations: 48)
            XCTAssertGreaterThan(stats.tokenDispatches, 0)
            XCTAssertGreaterThan(stats.promotions, 0)
            XCTAssertGreaterThan(cold.nativeBasicBlockNanoseconds, 0)
            XCTAssertTrue(cold.saveACECache())
            let warm = SoftwareARM64Backend(virtualCPUIndex: cpu, cacheDirectory: directory)
            let restored = try runLoop(warm, iterations: 3)
            XCTAssertGreaterThan(restored.cacheHits, 0)
            XCTAssertGreaterThan(restored.tokenDispatches, 0)
            XCTAssertEqual(restored.constructions, 0)
        }
    }

    func testDamagedCacheRecoversAndFreshProfilingReplacesStaleSamples() throws {
        let directory = try makeCacheDirectory()
        let plans = directory.appendingPathComponent("vcpu0.plans")
        let profile = plans.appendingPathExtension("profile")
        try Data("bad cache".utf8).write(to: plans)
        try Data("stale profile".utf8).write(to: profile)
        let backend = SoftwareARM64Backend(virtualCPUIndex: 0, cacheDirectory: directory)
        let first = try runLoop(backend, iterations: 48)
        XCTAssertGreaterThan(first.promotions, 0)
        XCTAssertTrue(backend.saveACECache())
        XCTAssertGreaterThan(try Data(contentsOf: plans).count, 18)
        XCTAssertTrue(try Data(contentsOf: profile).isEmpty)
        let sampled = try runLoop(backend, iterations: 2048 * 260)
        XCTAssertGreaterThan(sampled.profiledBlocks, 256)
        XCTAssertTrue(backend.saveACECache())
        let rows = try String(contentsOf: profile, encoding: .utf8).split(separator: "\n")
        XCTAssertEqual(rows.count, 256)
        XCTAssertTrue(rows.allSatisfy { $0 == "d2824680 f2aacf00 91000400 91000402 17fffffb" })
    }
}
