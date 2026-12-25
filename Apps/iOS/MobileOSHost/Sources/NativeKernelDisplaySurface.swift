import ARM64VizCore
import MetalKit
import PineconeNativeKernel
import SwiftUI

/// The runtime owns rendering and the MTKView delegate. Pinecone owns the view
/// and forwards UIKit contacts using Kernarium's absolute touchscreen range.
final class NativeKernelMetalView: MTKView {
    var sendContact: ((UInt32, UInt32, UInt32, TouchPhase) -> Void)?
    var attachedToWindow: (() -> Void)?
    private var slots: [ObjectIdentifier: UInt32] = [:]

    private var guestSize: CGSize
    private var previousBounds: CGRect = .zero

    init(initialSize: CGSize) {
        guestSize = initialSize
        super.init(frame: .zero, device: MTLCreateSystemDefaultDevice())
        isMultipleTouchEnabled = true
        backgroundColor = .black
        layer.contentsGravity = .resizeAspect
        autoResizeDrawable = false
        drawableSize = initialSize
    }

    required init(coder: NSCoder) {
        fatalError("NativeKernelMetalView is created programmatically")
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        guard bounds != previousBounds else { return }
        previousBounds = bounds
        cancelActiveContacts()
        guard let layout = NativeDisplayLayout(points: bounds.size),
              drawableSize != layout.pixels else { return }

        // Kernarium coalesces MTKView size changes for 150 ms. Keep this view
        // attached and let its delegate request the settled virtio mode.
        drawableSize = layout.pixels
        setNeedsDisplay()
    }

    // The requested mode can differ from the scanout until Phoc commits.
    // This is the geometry callback from Kernarium's iOS display delegate.
    @objc(umlSetGuestDisplayWidth:height:)
    private func applyScanout(width: UInt32, height: UInt32) {
        guard width > 0, height > 0 else { return }
        let size = CGSize(width: Int(width), height: Int(height))
        guard guestSize != size else { return }
        cancelActiveContacts()
        guestSize = size
    }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        if window == nil { cancelActiveContacts() }
        guard window != nil, let attachedToWindow else { return }
        self.attachedToWindow = nil
        attachedToWindow()
    }

    func cancelActiveContacts() {
        for slot in slots.values { sendContact?(slot, 0, 0, .cancel) }
        slots.removeAll()
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        for touch in touches {
            guard let slot = (UInt32(0)..<10).first(where: { !slots.values.contains($0) }) else {
                continue
            }
            slots[ObjectIdentifier(touch)] = slot
            forward(touch, slot: slot, phase: .down)
        }
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        for touch in touches {
            guard let slot = slots[ObjectIdentifier(touch)] else { continue }
            forward(touch, slot: slot, phase: .move)
        }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        finish(touches, phase: .up)
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        finish(touches, phase: .cancel)
    }

    private func finish(_ touches: Set<UITouch>, phase: TouchPhase) {
        for touch in touches {
            guard let slot = slots.removeValue(forKey: ObjectIdentifier(touch)) else { continue }
            forward(touch, slot: slot, phase: phase)
        }
    }

    private func forward(_ touch: UITouch, slot: UInt32, phase: TouchPhase) {
        let viewport = NativeDisplayLayout.viewport(in: bounds, drawable: drawableSize, guest: guestSize)
        guard let contact = NativeDisplayLayout.contact(at: touch.location(in: self), in: viewport) else {
            slots.removeValue(forKey: ObjectIdentifier(touch))
            if phase != .down { sendContact?(slot, 0, 0, .cancel) }
            return
        }
        sendContact?(slot, contact.x, contact.y, phase)
    }
}

struct NativeKernelDisplaySurface: UIViewRepresentable {
    let view: NativeKernelMetalView

    func makeUIView(context: Context) -> NativeKernelMetalView { view }

    func updateUIView(_ view: NativeKernelMetalView, context: Context) {}
}
