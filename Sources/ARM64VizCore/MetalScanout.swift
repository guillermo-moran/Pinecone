import Foundation
import Metal
import ARM64VizDevices

/// A GPU-only handoff. Holding a frame prevents reuse of its scanout texture.
/// Encode the wait before the first encoder that samples the texture.
public final class VirtualMetalFrame: @unchecked Sendable {
    public let generation: UInt64
    public var texture: MTLTexture { surface.texture }
    public let cursor: (x: Int, y: Int, pixels: [UInt8])?
    private let surface: MetalScanoutSurface

    init(surface: MetalScanoutSurface, generation: UInt64,
         cursor: (x: Int, y: Int, pixels: [UInt8])?) {
        self.surface = surface
        self.generation = generation
        self.cursor = cursor
    }

    public func prepareForSampling(on command: MTLCommandBuffer) {
        command.encodeWaitForEvent(surface.event, value: surface.value)
        command.addCompletedHandler { [self] _ in _fixLifetime(self) }
    }

    /// Explicit screenshots and legacy CPU clients only.
    public func readPixels() -> [UInt8] {
        let width = texture.width, height = texture.height
        var pixels = surface.readPixels()
        if let cursor {
            let x = max(0, cursor.x), y = max(0, cursor.y)
            let w = min(width, cursor.x + 64) - x, h = min(height, cursor.y + 64) - y
            if w > 0 && h > 0 {
                _ = cursor.pixels.withUnsafeBytes { source in
                    pixels.withUnsafeMutableBytes { output in
                        avz_framebuffer_source_over_bgra8(source.baseAddress, 256, x - cursor.x, y - cursor.y,
                            output.baseAddress, width * 4, x, y, w, h)
                    }
                }
            }
        }
        return pixels
    }
}

final class MetalScanoutSurface {
    let texture: MTLTexture
    let event: MTLSharedEvent
    var value: UInt64 = 0

    init?(device: MTLDevice, width: Int, height: Int) {
        let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm,
            width: width, height: height, mipmapped: false)
        desc.storageMode = .shared
        desc.usage = [.renderTarget, .shaderRead]
        guard let texture = device.makeTexture(descriptor: desc),
              let event = device.makeSharedEvent() else { return nil }
        self.texture = texture
        self.event = event
    }

    func readPixels() -> [UInt8] {
        var pixels = [UInt8](repeating: 0, count: texture.width * texture.height * 4)
        if event.signaledValue < value {
            let ready = DispatchSemaphore(value: 0)
            event.notify(MTLSharedEventListener(), atValue: value) { _, _ in ready.signal() }
            guard ready.wait(timeout: .now() + 2) == .success else { return pixels }
        }
        pixels.withUnsafeMutableBytes {
            texture.getBytes($0.baseAddress!, bytesPerRow: texture.width * 4,
                             from: MTLRegionMake2D(0, 0, texture.width, texture.height), mipmapLevel: 0)
        }
        return pixels
    }
}

/// Only the serialized device command path mutates this pool. Keep a bounded
/// number of surfaces even if a consumer retains old snapshots indefinitely.
final class MetalScanoutPool {
    private let device: MTLDevice
    private var slots: [MetalScanoutSurface] = []
    private var unsupported = false

    init(device: MTLDevice) { self.device = device }

    func capture(_ renderer: NativeVirGLRenderer, id: UInt32, width: Int, height: Int) -> MetalScanoutSurface? {
        guard !unsupported else { return nil }
        let available = slots.indices.first { isKnownUniquelyReferenced(&slots[$0]) }
        let surface: MetalScanoutSurface
        if let available {
            surface = slots[available]
        } else {
            guard slots.count < 4, let next = MetalScanoutSurface(device: device, width: width, height: height)
            else { return nil }
            slots.append(next)
            surface = next
        }
        surface.value &+= 1
        guard renderer.scanout(id: id, into: surface) else {
            unsupported = true
            return nil
        }
        return surface
    }
}
