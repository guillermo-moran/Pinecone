import UIKit

/// Gives the runtime's bounded guest writeback/suspend operation time to finish
/// after the scene leaves the foreground. UIKit owns the final deadline.
@MainActor
final class NativeKernelBackgroundLease {
    private var identifier: UIBackgroundTaskIdentifier = .invalid
    var onExpiration: (() -> Void)?

    init() {
        identifier = UIApplication.shared.beginBackgroundTask(withName: "Native kernel suspend") { [weak self] in
            guard let self else { return }
            if let onExpiration = self.onExpiration {
                onExpiration()
            } else {
                self.finish()
            }
        }
    }

    func finish() {
        onExpiration = nil
        guard identifier != .invalid else { return }
        UIApplication.shared.endBackgroundTask(identifier)
        identifier = .invalid
    }
}
