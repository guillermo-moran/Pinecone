import SwiftUI

@main
struct MobileOSHostApp: App {
    @StateObject private var model = MobileOSHostModel()
    @Environment(\.scenePhase) private var scenePhase

    var body: some Scene {
        WindowGroup {
            ContentView()
                .environmentObject(model)
                .onChange(of: scenePhase, initial: true) { _, phase in
                    switch phase {
                    case .active: model.setActivity(.active)
                    case .inactive: model.setActivity(.inactive)
                    case .background: model.setActivity(.background)
                    @unknown default: model.setActivity(.background)
                    }
#if PINECONE_PGO_TRAINING
                    if phase == .background {
                        do { try PineconeTrainingProfile.save() }
                        catch { NSLog("Could not export LLVM training profile: %@", String(describing: error)) }
                    }
#endif
                }
        }
    }
}

#if PINECONE_PGO_TRAINING
// These LLVM runtime entry points are linked only in instrumented builds.
@_silgen_name("__llvm_profile_get_size_for_buffer")
private func trainingProfileSize() -> UInt64
@_silgen_name("__llvm_profile_write_buffer")
private func writeTrainingProfile(_ bytes: UnsafeMutableRawPointer) -> Int32

private enum PineconeTrainingProfile {
    private static let session = UUID().uuidString

    static func save() throws {
        let directory = try FileManager.default.url(for: .documentDirectory, in: .userDomainMask,
                                                    appropriateFor: nil, create: true)
            .appendingPathComponent("ACEProfiles", isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        guard let length = Int(exactly: trainingProfileSize()), length > 0 else {
            throw CocoaError(.fileReadCorruptFile)
        }
        var bytes = Data(count: length)
        let status = bytes.withUnsafeMutableBytes { (buffer: UnsafeMutableRawBufferPointer) in
            writeTrainingProfile(buffer.baseAddress!)
        }
        guard status == 0 else { throw CocoaError(.fileWriteUnknown) }
        // Counters accumulate until process exit. Replace earlier snapshots
        // from this session so merging a directory counts each session once.
        try bytes.write(to: directory.appendingPathComponent("\(session).profraw"), options: .atomic)
    }
}
#endif
