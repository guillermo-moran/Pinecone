// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
#if canImport(Darwin)
import Darwin
#endif

public enum NativeKernelGuest: String, Codable, Sendable {
    case alpine
}

public enum NativeKernelError: LocalizedError {
    case invalidConfiguration(String)
    case missingArtifacts(String)
    case runtime(String, Int32)

    public var errorDescription: String? {
        switch self {
        case .invalidConfiguration(let message), .missingArtifacts(let message): return message
        case .runtime(let message, let status): return "\(message) (\(status))"
        }
    }
}

public struct NativeKernelConfiguration: Sendable {
    public let guest: NativeKernelGuest
    public let runtimeExecutableURL: URL
    public let rootfsURL: URL?
    public let overlayURL: URL?
    public let memoryMiB: UInt32
    public let processorCount: UInt32
    public let width: UInt32
    public let height: UInt32
    public let dotsPerInch: UInt32

    public init(guest: NativeKernelGuest, runtimeExecutableURL: URL,
                rootfsURL: URL? = nil, overlayURL: URL? = nil,
                memoryMiB: UInt32 = 2048, processorCount: UInt32 = 2,
                width: UInt32 = 720, height: UInt32 = 1280, dotsPerInch: UInt32 = 240) {
        self.guest = guest
        self.runtimeExecutableURL = runtimeExecutableURL
        self.rootfsURL = rootfsURL
        self.overlayURL = overlayURL
        self.memoryMiB = memoryMiB
        self.processorCount = processorCount
        self.width = width
        self.height = height
        self.dotsPerInch = dotsPerInch
    }

    public func validate() throws {
        guard memoryMiB >= 512, memoryMiB <= 1_048_576, memoryMiB % 64 == 0,
              (1...8).contains(processorCount), (1...16_384).contains(width),
              (1...16_384).contains(height), (1...2_000).contains(dotsPerInch) else {
            throw NativeKernelError.invalidConfiguration("Native kernel memory must be a multiple of 64 MiB, at least 512 MiB; vCPUs must be 1–8 and display geometry must be valid.")
        }
        try Self.requireReadableFile(runtimeExecutableURL, label: "Native kernel runtime executable")
        guard let rootfsURL, let overlayURL else {
            throw NativeKernelError.missingArtifacts("Alpine native boot requires a UML-compatible root filesystem and writable overlay path.")
        }
        try Self.requireReadableFile(rootfsURL, label: "Alpine root filesystem")
        if rootfsURL.pathExtension.lowercased() == "ext4" {
            let attributes = try FileManager.default.attributesOfItem(atPath: rootfsURL.path)
            guard let mode = attributes[.posixPermissions] as? NSNumber, mode.intValue & 0o222 == 0 else {
                throw NativeKernelError.invalidConfiguration("A native Alpine ext4 root filesystem must be read-only.")
            }
        }
        try Self.validateWritableDisk(overlayURL, source: rootfsURL)
    }

    private static func requireReadableFile(_ url: URL, label: String) throws {
        var isDirectory: ObjCBool = false
        guard url.isFileURL, !url.path.utf8.contains(0),
              FileManager.default.fileExists(atPath: url.path, isDirectory: &isDirectory),
              !isDirectory.boolValue, FileManager.default.isReadableFile(atPath: url.path) else {
            throw NativeKernelError.missingArtifacts("\(label) is missing or unreadable at \(url.path).")
        }
    }

    private static func validateWritableDisk(_ url: URL, source: URL) throws {
        guard url.isFileURL, !url.path.utf8.contains(0),
              url.resolvingSymlinksInPath().standardizedFileURL != source.resolvingSymlinksInPath().standardizedFileURL else {
            throw NativeKernelError.invalidConfiguration("The writable guest disk must have its own local file path.")
        }
        try requireReadableFile(url, label: "Alpine overlay")
        guard FileManager.default.isWritableFile(atPath: url.path) else {
            throw NativeKernelError.invalidConfiguration("Guest disk is not a writable file at \(url.path).")
        }
    }
}

public enum NativeKernelArtifacts {
    public static let upstreamRevision = "93b26e2c51e10bbdc3281841cf634c44306688dd"

    /// A staged Alpine manifest takes precedence. Discovery reports any
    /// validation error so a broken native installation cannot silently fall back.
    public static func shouldUseNativeKernel(searchDirectories: [URL]) -> Bool {
        return searchDirectories.contains { root in
            FileManager.default.fileExists(atPath: root
                .appendingPathComponent(NativeKernelGuest.alpine.rawValue, isDirectory: true)
                .appendingPathComponent("manifest.json").path)
        }
    }

    private struct Manifest: Decodable {
        let schemaVersion: Int
        let upstreamRevision: String
        let guest: NativeKernelGuest
        let runtimeExecutablePath: String
        let rootfsPath: String?
        let overlayPath: String?
        let stateIdentifier: String?
    }

    public static func discover(guest: NativeKernelGuest, searchDirectories: [URL],
                                frameworksDirectory: URL? = nil,
                                stateDirectory: URL? = nil,
                                bundleResources: URL? = Bundle.main.resourceURL,
                                display: NativeDisplayLayout? = nil) throws -> NativeKernelConfiguration {
        for root in searchDirectories {
            let directory = root.appendingPathComponent(guest.rawValue, isDirectory: true)
            let manifestURL = directory.appendingPathComponent("manifest.json")
            guard FileManager.default.fileExists(atPath: manifestURL.path) else { continue }
            let manifest: Manifest
            do {
                manifest = try JSONDecoder().decode(Manifest.self, from: Data(contentsOf: manifestURL))
            } catch {
                throw NativeKernelError.invalidConfiguration("Invalid native kernel manifest at \(manifestURL.path): \(error.localizedDescription)")
            }
            guard manifest.schemaVersion == 1, manifest.guest == guest,
                  manifest.upstreamRevision == upstreamRevision else {
                throw NativeKernelError.invalidConfiguration("Native kernel manifest must match schema 1, the selected guest and the pinned Kernarium revision \(upstreamRevision).")
            }
            if let identifier = manifest.stateIdentifier {
                guard (1...64).contains(identifier.utf8.count), identifier.utf8.allSatisfy({ byte in
                    (65...90).contains(byte) || (97...122).contains(byte) ||
                        (48...57).contains(byte) || byte == 45 || byte == 95
                }) else {
                    throw NativeKernelError.invalidConfiguration("Native kernel stateIdentifier must contain 1–64 ASCII letters, digits, underscores or hyphens.")
                }
            }
            var executable = try resolve(manifest.runtimeExecutablePath, in: directory)
            if !FileManager.default.fileExists(atPath: executable.path), let frameworksDirectory {
                let components = executable.pathComponents
                if let index = components.lastIndex(where: { $0.hasSuffix(".framework") }),
                   index + 2 == components.count {
                    executable = frameworksDirectory.appendingPathComponent(components[index])
                        .appendingPathComponent(components[index + 1])
                }
            }
            var rootfs = try resolve(manifest.rootfsPath, in: directory)
            if let source = rootfs, source.pathExtension.lowercased() == "ext4",
               let bundleResources, stateDirectory != nil,
               root.resolvingSymlinksInPath().standardizedFileURL.path ==
                    bundleResources.appendingPathComponent("NativeKernel").resolvingSymlinksInPath().standardizedFileURL.path {
                let attributes = try FileManager.default.attributesOfItem(atPath: source.path)
                if let mode = attributes[.posixPermissions] as? NSNumber, mode.intValue & 0o222 != 0 {
                    rootfs = try readOnlyBundleCopy(source)
                }
            }
            let seed = try resolve(manifest.overlayPath, in: directory)
            let overlay: URL?
            if let stateDirectory {
                guard stateDirectory.isFileURL else {
                    throw NativeKernelError.invalidConfiguration("Native kernel state requires a local directory.")
                }
                let imageStateDirectory = manifest.stateIdentifier.map {
                    stateDirectory.appendingPathComponent($0, isDirectory: true)
                } ?? stateDirectory
                try FileManager.default.createDirectory(at: imageStateDirectory, withIntermediateDirectories: true)
                let disk = imageStateDirectory.appendingPathComponent("rootfs.cow")
                if !FileManager.default.fileExists(atPath: disk.path), let seed,
                   FileManager.default.fileExists(atPath: seed.path) {
                    try installSeed(seed, at: disk)
                }
                overlay = disk
            } else {
                overlay = seed
            }
            let configuration = NativeKernelConfiguration(guest: guest, runtimeExecutableURL: executable,
                rootfsURL: rootfs, overlayURL: overlay,
                width: display?.width ?? 720, height: display?.height ?? 1280)
            try configuration.validate()
            return configuration
        }
        throw NativeKernelError.missingArtifacts("No native kernel manifest found for \(guest.rawValue). Stage NativeKernel/\(guest.rawValue)/manifest.json with its matching runtime and guest images.")
    }

    // Simulator installation can normalize a signed 0444 resource to 0644.
    // Clone it outside the bundle. Replacing the disposable copy on each boot
    // also picks up a newly installed image with the same name and size.
    private static func readOnlyBundleCopy(_ source: URL) throws -> URL {
        let manager = FileManager.default
        let directory = manager.temporaryDirectory.appendingPathComponent("PineconeNativeBase", isDirectory: true)
        try manager.createDirectory(at: directory, withIntermediateDirectories: true)
        let target = directory.appendingPathComponent("rootfs.ext4")
        let copy = directory.appendingPathComponent(UUID().uuidString)
        defer { try? manager.removeItem(at: copy) }
        try manager.copyItem(at: source, to: copy)
        try manager.setAttributes([.posixPermissions: 0o400], ofItemAtPath: copy.path)
        // Foundation's replaceItem needs a writable destination. POSIX rename
        // atomically replaces the directory entry without opening the old disk.
        guard rename(copy.path, target.path) == 0 else {
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno))
        }
        return target
    }

    private static func installSeed(_ seed: URL, at disk: URL) throws {
        let temporary = disk.deletingLastPathComponent()
            .appendingPathComponent(".\(disk.lastPathComponent).\(UUID().uuidString).partial")
        defer { try? FileManager.default.removeItem(at: temporary) }
        try FileManager.default.copyItem(at: seed, to: temporary)
        // A seed copied from a signed app bundle can have a read-only mode.
        try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: temporary.path)
#if canImport(Darwin)
        // Exclusive rename atomically publishes a complete sibling copy and
        // cannot replace a disk another discovery has already installed.
        let result = temporary.path.withCString { source in
            disk.path.withCString { destination in
                renamex_np(source, destination, UInt32(RENAME_EXCL))
            }
        }
        if result != 0 {
            let code = errno
            guard code == EEXIST else {
                throw NSError(domain: NSPOSIXErrorDomain, code: Int(code))
            }
        }
#else
        do {
            // A hard link also publishes without replacing an existing disk.
            try FileManager.default.linkItem(at: temporary, to: disk)
        } catch {
            guard FileManager.default.fileExists(atPath: disk.path) else { throw error }
        }
#endif
    }

    private static func resolve(_ path: String?, in directory: URL) throws -> URL? {
        try path.map { try resolve($0, in: directory) }
    }

    private static func resolve(_ path: String, in directory: URL) throws -> URL {
        guard !path.isEmpty, !path.utf8.contains(0), !path.contains("://") else {
            throw NativeKernelError.invalidConfiguration("Native kernel manifest contains an invalid local path.")
        }
        if path.hasPrefix("/") { return URL(fileURLWithPath: path).standardizedFileURL }
        let base = directory.resolvingSymlinksInPath().standardizedFileURL
        let result = base.appendingPathComponent(path).resolvingSymlinksInPath().standardizedFileURL
        guard result.path.hasPrefix(base.path + "/") else {
            throw NativeKernelError.invalidConfiguration("Relative native kernel manifest paths must stay inside the guest directory.")
        }
        return result
    }
}
