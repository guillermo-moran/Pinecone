import Foundation

/// Selected at machine creation. The environment override lets Release builds
/// run an A/B test without changing the guest or the number of online CPUs.
public enum VCPUScheduling: Sendable {
    case fixed, adaptive

    public static let applicationDefault: Self =
        ProcessInfo.processInfo.environment["PINECONE_ADAPTIVE_SMP"] == "0" ? .fixed : .adaptive
}

/// Owned by one vCPU. Measure time inside the interpreter against elapsed
/// host time, including WFI, host work and waits for the other CPUs. Never
/// change the guest counter rate or the caller's wall-clock deadline.
struct VCPULoad {
    private var start: UInt64?
    private var busy: UInt64 = 0
    private(set) var sustained = false
    private(set) var utilization = 0

    mutating func record(from begin: UInt64, to end: UInt64, steps: Int) {
        let first = start ?? begin
        start = first
        let elapsed = end &- first
        if steps > 0 { busy &+= end &- begin }
        guard elapsed >= 50_000_000 else { return }
        // Ignore long gaps such as a suspended app.
        utilization = elapsed > 250_000_000 ? 0 : Int(min(busy, elapsed) * 100 / elapsed)
        sustained = utilization >= (sustained ? 50 : 75)
        start = end
        busy = 0
    }

    func canBatch(at now: UInt64, responsive: Bool) -> Bool {
        guard !responsive, sustained, let start else { return false }
        return now &- start <= 100_000_000
    }
}
