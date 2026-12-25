// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
#if canImport(CoreGraphics)
import CoreGraphics
#endif

/// The guest uses scale 1. Keep controls close to their size in points,
/// even on a high-density device. The old portrait panel is our pixel budget.
public struct NativeDisplayLayout: Equatable, Sendable {
    public let width: UInt32
    public let height: UInt32
    public var pixels: CGSize { CGSize(width: Int(width), height: Int(height)) }

    public init?(points: CGSize) {
        guard points.width.isFinite, points.height.isFinite,
              points.width >= 1, points.height >= 1 else { return nil }
        // Leave room for phone apps on compact windows. Avoid allocating a
        // full Retina framebuffer or advertising intermediate zero-size modes.
        let shortest = min(points.width, points.height)
        let longest = max(points.width, points.height)
        let budget: CGFloat = 720 * 1280
        // Allow two launcher rows above the dock on short landscape screens.
        // The area and edge caps still take priority in very wide windows.
        let scale = min(max(1, 400 / points.width, 560 / points.height), 1920 / longest,
                        sqrt(budget / (shortest * longest)))
        // DRM CVT custom timings use horizontal multiples of eight. Compute
        // height from the aligned width so both layers fit the same rectangle.
        let aligned = max(8, (points.width * scale / 8).rounded(.down) * 8)
        width = UInt32(aligned)
        let rows = (aligned * (points.height / points.width)).rounded()
        height = UInt32(min(1920, (budget / aligned).rounded(.down), max(1, rows)))
    }

    /// Metal aspect-fits the active scanout into the drawable. Core Animation
    /// fits that drawable into the current view while a size change settles.
    public static func viewport(in bounds: CGRect, drawable: CGSize, guest: CGSize) -> CGRect {
        func fit(_ size: CGSize, inside rect: CGRect) -> CGRect {
            guard rect.width > 0, rect.height > 0, size.width > 0, size.height > 0 else { return .zero }
            let scale = min(rect.width / size.width, rect.height / size.height)
            let w = size.width * scale, h = size.height * scale
            return CGRect(x: rect.midX - w / 2, y: rect.midY - h / 2, width: w, height: h)
        }
        return fit(guest, inside: fit(drawable, inside: bounds))
    }

    public static func contact(at point: CGPoint, in viewport: CGRect) -> (x: UInt32, y: UInt32)? {
        guard viewport.width > 0, viewport.height > 0, viewport.contains(point) else { return nil }
        func coordinate(_ fraction: CGFloat) -> UInt32 {
            UInt32((min(1, max(0, fraction)) * 32767).rounded())
        }
        return (coordinate((point.x - viewport.minX) / viewport.width),
                coordinate((point.y - viewport.minY) / viewport.height))
    }
}
