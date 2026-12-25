// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import PineconeNativeKernel
import XCTest

final class NativeKernelConfigurationTests: XCTestCase {
    private func makeDirectory() throws -> URL {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("PineconeNativeKernelTests-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        addTeardownBlock { try FileManager.default.removeItem(at: directory) }
        return directory
    }

    private func manifest(runtimePath: String = "runtime.framework/runtime", revision: String = NativeKernelArtifacts.upstreamRevision) -> [String: Any] {
        ["schemaVersion": 1, "upstreamRevision": revision, "guest": "alpine",
         "runtimeExecutablePath": runtimePath, "rootfsPath": "rootfs.img", "overlayPath": "overlay.cow"]
    }

    private func writeManifest(_ value: [String: Any], at root: URL) throws {
        let directory = root.appendingPathComponent("alpine", isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        try JSONSerialization.data(withJSONObject: value).write(to: directory.appendingPathComponent("manifest.json"))
    }

    func testRejectsManifestEscapingGuestDirectory() throws {
        let root = try makeDirectory()
        try writeManifest(manifest(runtimePath: "../../runtime"), at: root)
        XCTAssertThrowsError(try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root])) {
            XCTAssertTrue($0.localizedDescription.contains("inside the guest directory"))
        }
    }

    func testRejectsManifestForDifferentSourceRevision() throws {
        let root = try makeDirectory()
        try writeManifest(manifest(revision: String(repeating: "0", count: 40)), at: root)
        XCTAssertThrowsError(try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root])) {
            XCTAssertTrue($0.localizedDescription.contains("pinned Kernarium revision"))
        }
    }

    func testRejectsInvalidMemoryBeforeLoadingRuntime() {
        let config = NativeKernelConfiguration(guest: .alpine,
            runtimeExecutableURL: URL(fileURLWithPath: "/missing/runtime"), memoryMiB: 513)
        XCTAssertThrowsError(try config.validate()) {
            XCTAssertTrue($0.localizedDescription.contains("multiple of 64"))
        }
    }

    func testFindsFrameworkInApplicationBundle() throws {
        let root = try makeDirectory()
        try writeManifest(manifest(), at: root)
        let guest = root.appendingPathComponent("alpine", isDirectory: true)
        let frameworks = root.appendingPathComponent("Frameworks", isDirectory: true)
        let framework = frameworks.appendingPathComponent("runtime.framework", isDirectory: true)
        try FileManager.default.createDirectory(at: framework, withIntermediateDirectories: true)
        try Data([0]).write(to: framework.appendingPathComponent("runtime"))
        try Data([0]).write(to: guest.appendingPathComponent("rootfs.img"))
        try Data([0]).write(to: guest.appendingPathComponent("overlay.cow"))
        let config = try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root], frameworksDirectory: frameworks)
        XCTAssertEqual(config.runtimeExecutableURL, framework.appendingPathComponent("runtime"))
        XCTAssertEqual(config.processorCount, 2)
        XCTAssertEqual(config.overlayURL, guest.appendingPathComponent("overlay.cow"))
        XCTAssertEqual(config.width, 720)
        XCTAssertEqual(config.height, 1280)

        let screen = try XCTUnwrap(NativeDisplayLayout(points: CGSize(width: 680, height: 904)))
        let sized = try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root],
            frameworksDirectory: frameworks, display: screen)
        XCTAssertEqual(sized.width, screen.width)
        XCTAssertEqual(sized.height, screen.height)
        XCTAssertEqual(sized.overlayURL, config.overlayURL)
    }

    func testRequiresReadOnlyExt4AndAnExistingOverlay() throws {
        let root = try makeDirectory()
        let disk = root.appendingPathComponent("rootfs.ext4")
        let overlay = root.appendingPathComponent("overlay.img")
        try Data([0]).write(to: disk)
        let config = NativeKernelConfiguration(guest: .alpine, runtimeExecutableURL: disk,
            rootfsURL: disk, overlayURL: overlay)
        XCTAssertThrowsError(try config.validate()) {
            XCTAssertTrue($0.localizedDescription.contains("read-only"))
        }
        try FileManager.default.setAttributes([.posixPermissions: 0o444], ofItemAtPath: disk.path)
        XCTAssertThrowsError(try config.validate()) {
            XCTAssertTrue($0.localizedDescription.contains("Alpine overlay"))
        }
        try Data([0]).write(to: overlay)
        try config.validate()
    }

    func testSimulatorReinstallsRefreshReadOnlyBaseAndKeepOverlay() throws {
        let bundle = try makeDirectory()
        let root = bundle.appendingPathComponent("NativeKernel")
        let guest = root.appendingPathComponent("alpine")
        let state = try makeDirectory()
        var value = manifest(runtimePath: "runtime")
        value["rootfsPath"] = "rootfs.ext4"
        try writeManifest(value, at: root)
        let source = guest.appendingPathComponent("rootfs.ext4")
        try Data([1]).write(to: source)
        try Data([2]).write(to: guest.appendingPathComponent("overlay.cow"))
        try Data([3]).write(to: guest.appendingPathComponent("runtime"))
        func discover() throws -> NativeKernelConfiguration {
            try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root],
                stateDirectory: state, bundleResources: bundle)
        }
        let first = try discover()
        let clone = try XCTUnwrap(first.rootfsURL)
        defer { try? FileManager.default.removeItem(at: clone) }
        XCTAssertNotEqual(clone, source)
        XCTAssertEqual(try Data(contentsOf: clone), Data([1]))
        XCTAssertTrue(FileManager.default.isWritableFile(atPath: source.path))
        try Data([4]).write(to: XCTUnwrap(first.overlayURL))
        try Data([5]).write(to: source)
        let second = try discover()
        XCTAssertEqual(try Data(contentsOf: XCTUnwrap(second.rootfsURL)), Data([5]))
        XCTAssertEqual(try Data(contentsOf: XCTUnwrap(second.overlayURL)), Data([4]))
        XCTAssertThrowsError(try NativeKernelArtifacts.discover(guest: .alpine,
            searchDirectories: [root], stateDirectory: state))
    }

    func testRejectsWritableDiskAliasingRootFilesystem() throws {
        let root = try makeDirectory()
        let disk = root.appendingPathComponent("rootfs.img")
        try Data([0]).write(to: disk)
        let alias = root.appendingPathComponent("overlay.cow")
        try FileManager.default.createSymbolicLink(at: alias, withDestinationURL: disk)
        let config = NativeKernelConfiguration(guest: .alpine, runtimeExecutableURL: disk,
            rootfsURL: disk, overlayURL: alias)
        XCTAssertThrowsError(try config.validate()) {
            XCTAssertTrue($0.localizedDescription.contains("own local file path"))
        }
    }

    func testCopiesWritableSeedOnceAndPreservesUserState() throws {
        let root = try makeDirectory()
        try writeManifest(manifest(runtimePath: "runtime"), at: root)
        let guest = root.appendingPathComponent("alpine", isDirectory: true)
        try Data([0]).write(to: guest.appendingPathComponent("runtime"))
        try Data([0]).write(to: guest.appendingPathComponent("rootfs.img"))
        let seed = guest.appendingPathComponent("overlay.cow")
        try Data([1, 2, 3]).write(to: seed)
        try FileManager.default.setAttributes([.posixPermissions: 0o444], ofItemAtPath: seed.path)
        let state = root.appendingPathComponent("state", isDirectory: true)
        let first = try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root], stateDirectory: state)
        let disk = try XCTUnwrap(first.overlayURL)
        XCTAssertEqual(try Data(contentsOf: disk), Data([1, 2, 3]))
        try Data([4, 5, 6]).write(to: disk)
        let second = try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root], stateDirectory: state)
        XCTAssertEqual(second.overlayURL, disk)
        XCTAssertEqual(try Data(contentsOf: disk), Data([4, 5, 6]))
        XCTAssertEqual(try Data(contentsOf: seed), Data([1, 2, 3]))
    }

    func testNativeKernelSelectionUsesOnlyTheAlpineManifest() throws {
        let root = try makeDirectory()
        let empty = try makeDirectory()
        let roots = [empty, root]
        XCTAssertFalse(NativeKernelArtifacts.shouldUseNativeKernel(searchDirectories: roots))
        XCTAssertThrowsError(try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: roots))

        let other = root.appendingPathComponent("other", isDirectory: true)
        try FileManager.default.createDirectory(at: other, withIntermediateDirectories: true)
        try Data().write(to: other.appendingPathComponent("manifest.json"))
        XCTAssertFalse(NativeKernelArtifacts.shouldUseNativeKernel(searchDirectories: roots))
        try writeManifest(manifest(), at: root)
        XCTAssertTrue(NativeKernelArtifacts.shouldUseNativeKernel(searchDirectories: roots))
        // The manifest is staged but the runtime is missing. Selection must
        // keep the native path and let discovery report the invalid installation.
        XCTAssertThrowsError(try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: roots))
    }

    func testRejectsUnsupportedGuestInAlpineManifest() throws {
        let root = try makeDirectory()
        var value = manifest()
        value["guest"] = "unknown"
        try writeManifest(value, at: root)
        XCTAssertThrowsError(try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root])) {
            XCTAssertTrue($0.localizedDescription.contains("Invalid native kernel manifest"))
        }
    }

    func testAlpineImagesKeepSeparateStateAndPreserveLegacyOverlay() throws {
        let root = try makeDirectory()
        var value = manifest(runtimePath: "runtime")
        try writeManifest(value, at: root)
        let guest = root.appendingPathComponent("alpine", isDirectory: true)
        try Data([0]).write(to: guest.appendingPathComponent("runtime"))
        try Data([0]).write(to: guest.appendingPathComponent("rootfs.img"))
        let seed = guest.appendingPathComponent("overlay.cow")
        try Data([1, 2, 3]).write(to: seed)
        let state = root.appendingPathComponent("state", isDirectory: true)
        try FileManager.default.createDirectory(at: state, withIntermediateDirectories: true)
        let legacyDisk = state.appendingPathComponent("rootfs.cow")
        try Data([9, 9, 9]).write(to: legacyDisk)

        func discover(_ identifier: String?) throws -> URL {
            value["stateIdentifier"] = identifier
            try writeManifest(value, at: root)
            let config = try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root], stateDirectory: state)
            XCTAssertEqual(config.guest, .alpine)
            XCTAssertEqual(config.dotsPerInch, 240)
            return try XCTUnwrap(config.overlayURL)
        }
        for (index, identifier) in ["alpine_stable", "alpine_edge"].enumerated() {
            let disk = try discover(identifier)
            XCTAssertEqual(disk, state.appendingPathComponent(identifier).appendingPathComponent("rootfs.cow"))
            XCTAssertEqual(try Data(contentsOf: disk), Data([1, 2, 3]))
            try Data([UInt8(index + 4)]).write(to: disk)
        }
        XCTAssertEqual(try Data(contentsOf: discover("alpine_stable")), Data([4]))
        XCTAssertEqual(try Data(contentsOf: discover("alpine_edge")), Data([5]))
        XCTAssertEqual(try discover(nil), legacyDisk)
        XCTAssertEqual(try Data(contentsOf: legacyDisk), Data([9, 9, 9]))
        XCTAssertEqual(try Data(contentsOf: seed), Data([1, 2, 3]))
    }

    func testRejectsUnsafeStateIdentifiers() throws {
        let root = try makeDirectory()
        for identifier in ["", "../other", "/absolute", "has space", "café", String(repeating: "a", count: 65)] {
            var value = manifest()
            value["stateIdentifier"] = identifier
            try writeManifest(value, at: root)
            XCTAssertThrowsError(try NativeKernelArtifacts.discover(guest: .alpine, searchDirectories: [root])) {
                XCTAssertTrue($0.localizedDescription.contains("stateIdentifier"), "\(identifier): \($0)")
            }
        }
    }
}
