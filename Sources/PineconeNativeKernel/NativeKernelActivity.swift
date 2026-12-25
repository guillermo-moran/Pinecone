/// The display can pause independently of the guest while the scene is
/// temporarily inactive. Only backgrounding requires a resident suspend.
public enum NativeKernelActivity: Sendable {
    case active, inactive, background

    /// Entering the foreground passes through inactive. Keep the guest
    /// suspended (and its background lease valid) until the scene is active.
    public mutating func transition(to next: Self) -> Bool {
        guard next != self, !(self == .background && next == .inactive) else { return false }
        self = next
        return true
    }
}
