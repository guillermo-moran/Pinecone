import ARM64Interpreter
import Dispatch

// Each loop increments X0 exactly once and returns to PC zero. Warm up first,
// then check the retired count and final registers for every timed sample.
func measure(_ name: String, code: [UInt32], calls: Int, budget: Int) throws {
    let cpu = try Interpreter(memorySize: 8192)
    cpu.state.x[1] = 4096
    try cpu.load(code)
    let warmup = try cpu.run(maxInstructions: code.count * 8192)
    precondition(warmup.reason == .instructionLimit && cpu.state.x[0] == 8192)

    let instructions = calls * budget
    var samples = [Double]()
    for round in 1...7 {
        let start = DispatchTime.now().uptimeNanoseconds
        for _ in 0..<calls {
            let result = try cpu.run(maxInstructions: budget)
            precondition(result.steps == budget && result.reason == .instructionLimit)
        }
        let elapsed = DispatchTime.now().uptimeNanoseconds - start
        precondition(cpu.state.pc == 0)
        precondition(cpu.state.x[0] == UInt64(8192 + round * instructions / code.count))
        samples.append(Double(elapsed) / Double(instructions))
    }
    let median = samples.sorted()[samples.count / 2]
    print(name, (median * 100).rounded() / 100, "ns/instruction")
}

let increment: UInt32 = 0x9100_0400 // add x0, x0, #1
let loop: [UInt32] = [increment, 0x17ff_ffff]
try measure("Single step", code: loop, calls: 180_000, budget: 1)
try measure("64-instruction slices", code: loop, calls: 60_000, budget: 64)
try measure("Integer branch", code: [
    increment, 0xf100_001f, 0x54ff_ffc1 // cmp x0, #0 / b.ne -8
], calls: 1, budget: 9_000_000)
try measure("SIMD broadcast", code: [
    0x4e01_0c00, increment, 0x17ff_fffe // dup v0.16b, w0 / add / b -8
], calls: 1, budget: 9_000_000)
try measure("RAM load and store", code: [
    0xf940_0020, increment, 0xf900_0020, 0x17ff_fffd // ldr / add / str / b -12
], calls: 1, budget: 8_000_000)
