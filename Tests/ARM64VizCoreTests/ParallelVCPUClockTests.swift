import ARM64VizNative
import XCTest
@testable import ARM64VizCore

final class ParallelVCPUClockTests: XCTestCase {
    func testPausedCounterPreservesEpochAcrossRateChanges() {
        let clock = ParallelVCPUClock()
        clock.setPaused(true)
        let frozen = clock.currentTicks
        clock.setTicksPerHostSecond(3_000_000)
        Thread.sleep(forTimeInterval: 0.01)
        XCTAssertEqual(clock.currentTicks, frozen)
        var native = clock.nativeConfiguration
        XCTAssertEqual(avz_native_counter_clock_read(&native), frozen)
        clock.setPaused(false)
        XCTAssertEqual(clock.nativeConfiguration.counter_anchor, frozen)
        XCTAssertEqual(clock.nativeConfiguration.frequency, 3_000_000)
        Thread.sleep(forTimeInterval: 0.002)
        XCTAssertGreaterThan(clock.currentTicks, frozen)
    }

    func testRateChangePreservesEpochAndRecomputesDeadlines() {
        let clock = ParallelVCPUClock(ticksPerHostSecond: 6_000_000)
        let oldEpoch = clock.nativeConfiguration
        let before = clock.currentTicks
        clock.setTicksPerHostSecond(24_000_000)
        let newEpoch = clock.nativeConfiguration
        XCTAssertEqual(oldEpoch.frequency, 6_000_000)
        XCTAssertEqual(newEpoch.frequency, 24_000_000)
        XCTAssertGreaterThanOrEqual(newEpoch.counter_anchor, before)
        XCTAssertGreaterThanOrEqual(clock.currentTicks, newEpoch.counter_anchor)
        XCTAssertEqual(clock.nanosecondsUntil(deadlineTicks: before), 0)
        let future = clock.currentTicks + 24_000_000
        XCTAssertGreaterThan(clock.nanosecondsUntil(deadlineTicks: future), 0)
        XCTAssertLessThanOrEqual(clock.nanosecondsUntil(deadlineTicks: future), 1_000_000_000)
        clock.reset()
        XCTAssertEqual(clock.nativeConfiguration.frequency, 6_000_000)
        XCTAssertEqual(clock.nativeConfiguration.counter_anchor, 0)
    }

    func testClusterResetRestoresBootClockAndLeavesCNTFRQUnchanged() throws {
        let machine = try MachineFactory.makeResearchMachine(virtualCPUCount: 2, parallelCounterTicksPerHostSecond: 1_000_000,
            parallelActiveCounterTicksPerHostSecond: 6_000_000)
        let cluster = try XCTUnwrap(machine.parallelVCPUCluster)
        defer { cluster.stop() }
        cluster.setCounterTicksPerHostSecond(12_000_000)
        XCTAssertEqual(cluster.counterTicksPerHostSecond, 12_000_000)
        XCTAssertEqual(machine.vm.systemRegisters.rawValue(for: ARM64SystemRegister.cntfrqEL0), 24_000_000)
        cluster.setCounterTicksPerHostSecond(0)
        XCTAssertEqual(cluster.counterTicksPerHostSecond, 12_000_000)
        machine.vm.reset(entryPoint: ARM64VizMachineLayout.toyEntryPoint)
        XCTAssertEqual(cluster.counterTicksPerHostSecond, 1_000_000)
    }

    func testSingleVCPUClockWaitsWithoutFastForwardingAndRestoresBootRate() throws {
        let machine = try MachineFactory.makeResearchMachine(virtualCPUCount: 1)
        let vm = machine.vm
        let entry = ARM64VizMachineLayout.toyEntryPoint
        try vm.memory.write32(0xd503_207f, at: entry) // wfi
        vm.reset(entryPoint: entry)
        vm.configureSingleVCPUCounter(ticksPerHostSecond: 8_000_000)
        vm.writeSystemRegister(ARM64SystemRegister.cntpCvalEL0, value: 48_000_000)
        vm.writeSystemRegister(ARM64SystemRegister.cntpCtlEL0, value: 1)
        XCTAssertEqual(try vm.run(maxSteps: 32).stopReason, .yielded)
        XCTAssertTrue(vm.activeVirtualCPUIsWaitingForInterrupt)
        XCTAssertEqual(try vm.run(maxSteps: 32).steps, 0)
        XCTAssertEqual(vm.timerFastForwardCount, 0)
        XCTAssertGreaterThan(try XCTUnwrap(vm.hostTimerWaitNanoseconds), 0)

        let before = try XCTUnwrap(vm.nativeCounterClock)
        vm.setSingleVCPUCounterRate(12_000_000)
        let after = try XCTUnwrap(vm.nativeCounterClock)
        XCTAssertEqual(after.frequency, 12_000_000)
        XCTAssertGreaterThanOrEqual(after.counter_anchor, before.counter_anchor)
        XCTAssertEqual(vm.systemRegisters.rawValue(for: ARM64SystemRegister.cntfrqEL0), 24_000_000)
        vm.reset(entryPoint: entry)
        XCTAssertEqual(vm.hostCounterTicksPerSecond, 8_000_000)
        XCTAssertFalse(vm.activeVirtualCPUIsWaitingForInterrupt)
    }
}
