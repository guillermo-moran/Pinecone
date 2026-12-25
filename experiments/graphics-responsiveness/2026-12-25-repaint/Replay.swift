import Foundation
import PineconeNativeKernel

// Test-only. Use the real absolute touch interface, compositor and VT log.
extension MobileOSHostModel {
    @MainActor func replay(_ session: NativeKernelSession) async {
        func pause(_ ms: Int) async { try? await Task.sleep(nanoseconds: UInt64(ms) * 1_000_000) }
        func tap(_ x: Double, _ y: Double) async {
            session.sendTouch(slot: 0, x: UInt32(x*32767), y: UInt32(y*32767), pressed: true)
            await pause(55)
            session.sendTouch(slot: 0, x: UInt32(x*32767), y: UInt32(y*32767), pressed: false)
        }
        for _ in 0..<240 {
            if terminal.text.contains("Phosh ready after guest initialization") {break}
            await pause(500)
        }
        await pause(12000)
        await tap(0.50,0.912)
        await pause(16000)
        for (x,y,app) in [(0.14,0.23,"org.gnome.Calculator"),(0.38,0.432,"org.gnome.TextEditor")] {
            await tap(x,y)
            for _ in 0..<160 {
                if terminal.text.contains("\"apps\":[\"" + app) {break}
                await pause(500)
            }
            await pause(5400)
            await tap(0.51,0.95)
            await pause(4250)
        }
        for _ in 0..<5 {
            for (x,y) in [(0.14,0.23),(0.51,0.95),(0.38,0.432),(0.51,0.95)] {
                await tap(x,y)
                await pause(2645)
            }
        }
    }
}
