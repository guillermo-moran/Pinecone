import Foundation

public enum BootUseCase: String, Codable, CaseIterable {
    case toyUART
    case linuxDirect
    case rawARM64Binary
    case proprietaryBoundary
}

public enum BootAdapterStatus: String, Codable {
    case runnable
    case loadable
    case planned
    case disabled
    case boundaryOnly
}

public enum BootArtifactKind: String, Codable, CaseIterable {
    case arm64KernelImage
    case initrd
    case deviceTreeBlob
    case diskImage
    case rootFilesystem
    case rawARM64Binary
    case metadataManifest
    case restrictedPackage
    case unknown
}

public struct BootArtifactDescriptor: Codable, Equatable {
    public let name: String
    public let byteCount: UInt64
    public let kind: BootArtifactKind

    public init(name: String, byteCount: UInt64, kind: BootArtifactKind? = nil) {
        self.name = name
        self.byteCount = byteCount
        self.kind = kind ?? BootArtifactClassifier.classify(name: name)
    }
}

public struct BootAdapterDescriptor: Codable, Equatable {
    public let identifier: String
    public let displayName: String
    public let useCase: BootUseCase
    public let status: BootAdapterStatus
    public let requiredArtifactKinds: [BootArtifactKind]
    public let optionalArtifactKinds: [BootArtifactKind]
    public let notes: [String]

    public init(
        identifier: String,
        displayName: String,
        useCase: BootUseCase,
        status: BootAdapterStatus,
        requiredArtifactKinds: [BootArtifactKind],
        optionalArtifactKinds: [BootArtifactKind] = [],
        notes: [String] = []
    ) {
        self.identifier = identifier
        self.displayName = displayName
        self.useCase = useCase
        self.status = status
        self.requiredArtifactKinds = requiredArtifactKinds
        self.optionalArtifactKinds = optionalArtifactKinds
        self.notes = notes
    }
}

public struct BootPlan: Codable, Equatable {
    public let adapter: BootAdapterDescriptor
    public let matchesArtifacts: Bool
    public let canLaunchNow: Bool
    public let findings: [String]
    public let warnings: [String]
    public let nextSteps: [String]

    public init(
        adapter: BootAdapterDescriptor,
        matchesArtifacts: Bool,
        canLaunchNow: Bool,
        findings: [String],
        warnings: [String],
        nextSteps: [String]
    ) {
        self.adapter = adapter
        self.matchesArtifacts = matchesArtifacts
        self.canLaunchNow = canLaunchNow
        self.findings = findings
        self.warnings = warnings
        self.nextSteps = nextSteps
    }
}

public protocol BootPlanningAdapter {
    var descriptor: BootAdapterDescriptor { get }
    func plan(for artifacts: [BootArtifactDescriptor], preferences: ARM64VizPreferences) -> BootPlan
}

public enum BootArtifactClassifier {
    public static func classify(name: String) -> BootArtifactKind {
        let lowercased = name.lowercased()
        let lastPathComponent = URL(fileURLWithPath: lowercased).lastPathComponent

        if ProprietaryGuestPolicy.defaultDeniedIdentifierSuffixes.contains(where: { lastPathComponent.hasSuffix($0) }) {
            return .restrictedPackage
        }

        if lastPathComponent.hasSuffix(".dtb") || lastPathComponent.hasSuffix(".dtbo") {
            return .deviceTreeBlob
        }

        if lastPathComponent.contains("initrd") ||
            lastPathComponent.contains("ramdisk") ||
            lastPathComponent.hasSuffix(".cpio") ||
            lastPathComponent.hasSuffix(".cpio.gz") {
            return .initrd
        }

        if lastPathComponent == "image" ||
            lastPathComponent.contains("vmlinuz") ||
            lastPathComponent.contains("kernel") ||
            lastPathComponent.hasSuffix(".elf") {
            return .arm64KernelImage
        }

        if lastPathComponent.hasSuffix(".ext4") {
            return .rootFilesystem
        }

        if lastPathComponent.hasSuffix(".json") {
            return .metadataManifest
        }

        if lastPathComponent.hasSuffix(".bin") {
            return .rawARM64Binary
        }

        if lastPathComponent.hasSuffix(".img") ||
            lastPathComponent.hasSuffix(".raw") ||
            lastPathComponent.hasSuffix(".qcow2") {
            return .diskImage
        }

        return .unknown
    }
}

public enum BootAdapterRegistry {
    public static let adapters: [any BootPlanningAdapter] = [
        ToyUARTPlanningAdapter(),
        RawARM64BinaryPlanningAdapter(),
        LinuxDirectBootPlanningAdapter(),
        ProprietaryBoundaryPlanningAdapter()
    ]

    public static func descriptors() -> [BootAdapterDescriptor] {
        adapters.map(\.descriptor)
    }

    public static func plans(
        for artifacts: [BootArtifactDescriptor],
        preferences: ARM64VizPreferences = .hardenedDefaults
    ) -> [BootPlan] {
        adapters.map { $0.plan(for: artifacts, preferences: preferences) }
    }
}

public struct ToyUARTPlanningAdapter: BootPlanningAdapter {
    public let descriptor = BootAdapterDescriptor(
        identifier: "toy-uart",
        displayName: "Toy UART Guest",
        useCase: .toyUART,
        status: .runnable,
        requiredArtifactKinds: [],
        notes: ["Runs the built-in toy ARM64 guest and virtual UART path."]
    )

    public init() {}

    public func plan(for artifacts: [BootArtifactDescriptor], preferences: ARM64VizPreferences) -> BootPlan {
        BootPlan(
            adapter: descriptor,
            matchesArtifacts: artifacts.isEmpty,
            canLaunchNow: artifacts.isEmpty,
            findings: artifacts.isEmpty ? [] : ["toy guest does not consume dropped boot images"],
            warnings: [],
            nextSteps: ["Run: swift run arm64viz run-toy"]
        )
    }
}

public struct RawARM64BinaryPlanningAdapter: BootPlanningAdapter {
    public let descriptor = BootAdapterDescriptor(
        identifier: "raw-arm64-binary",
        displayName: "Raw ARM64 Binary",
        useCase: .rawARM64Binary,
        status: .planned,
        requiredArtifactKinds: [.rawARM64Binary],
        optionalArtifactKinds: [.metadataManifest],
        notes: ["Will load a flat open ARM64 binary at a configured physical address."]
    )

    public init() {}

    public func plan(for artifacts: [BootArtifactDescriptor], preferences: ARM64VizPreferences) -> BootPlan {
        standardPlan(
            descriptor: descriptor,
            artifacts: artifacts,
            preferences: preferences,
            nextSteps: ["Add load address metadata.", "Map UART and RAM.", "Use the software backend for first execution."]
        )
    }
}

public struct LinuxDirectBootPlanningAdapter: BootPlanningAdapter {
    public let descriptor = BootAdapterDescriptor(
        identifier: "linux-direct",
        displayName: "Alpine Linux Direct Boot",
        useCase: .linuxDirect,
        status: .loadable,
        requiredArtifactKinds: [.arm64KernelImage],
        optionalArtifactKinds: [.initrd, .deviceTreeBlob, .diskImage, .rootFilesystem],
        notes: ["Loads an ARM64 Linux Image with optional initramfs and Alpine root filesystem, passing the FDT address in x0."]
    )

    public init() {}

    public func plan(for artifacts: [BootArtifactDescriptor], preferences: ARM64VizPreferences) -> BootPlan {
        standardPlan(
            descriptor: descriptor,
            artifacts: artifacts,
            preferences: preferences,
            nextSteps: [
                "Use prepare-linux to verify the kernel, initramfs and disk handoff.",
                "Use run-linux-trace to observe the Alpine shell on the serial console."
            ]
        )
    }
}

public struct ProprietaryBoundaryPlanningAdapter: BootPlanningAdapter {
    public let descriptor = BootAdapterDescriptor(
        identifier: "proprietary-boundary",
        displayName: "Proprietary Guest Boundary",
        useCase: .proprietaryBoundary,
        status: .boundaryOnly,
        requiredArtifactKinds: [.metadataManifest],
        notes: ["Validates metadata only. It does not ingest, extract, decrypt, or boot proprietary OS packages."]
    )

    public init() {}

    public func plan(for artifacts: [BootArtifactDescriptor], preferences: ARM64VizPreferences) -> BootPlan {
        var findings = restrictedArtifactFindings(artifacts, preferences: preferences)
        let hasManifest = artifacts.contains { $0.kind == .metadataManifest }
        if !hasManifest {
            findings.append("metadata manifest is required for proprietary boundary review")
        }

        return BootPlan(
            adapter: descriptor,
            matchesArtifacts: hasManifest,
            canLaunchNow: false,
            findings: findings,
            warnings: [
                "boundary-only adapter never boots proprietary packages",
                "human legal and security review required before any new proprietary guest adapter"
            ],
            nextSteps: ["Validate metadata with validate-manifest.", "Use open guests for VM bring-up."]
        )
    }
}

private func standardPlan(
    descriptor: BootAdapterDescriptor,
    artifacts: [BootArtifactDescriptor],
    preferences: ARM64VizPreferences,
    nextSteps: [String]
) -> BootPlan {
    var findings = restrictedArtifactFindings(artifacts, preferences: preferences)
    let artifactKinds = Set(artifacts.map(\.kind))
    let missingKinds = descriptor.requiredArtifactKinds.filter { !artifactKinds.contains($0) }
    for kind in missingKinds {
        findings.append("missing required artifact kind \(kind.rawValue)")
    }

    let acceptedKinds = Set(descriptor.requiredArtifactKinds + descriptor.optionalArtifactKinds)
    let hasAcceptedArtifact = artifacts.isEmpty ? descriptor.requiredArtifactKinds.isEmpty : artifacts.contains {
        acceptedKinds.contains($0.kind)
    }

    return BootPlan(
        adapter: descriptor,
        matchesArtifacts: hasAcceptedArtifact && missingKinds.isEmpty,
        canLaunchNow: descriptor.status == .runnable && findings.isEmpty,
        findings: findings,
        warnings: warnings(for: descriptor.status),
        nextSteps: nextSteps
    )
}

private func warnings(for status: BootAdapterStatus) -> [String] {
    switch status {
    case .runnable:
        return []
    case .loadable:
        return ["Use run-linux-trace to execute the prepared Linux boot configuration."]
    case .planned:
        return ["adapter is planned but not implemented as a launcher"]
    case .disabled:
        return ["adapter is disabled for the current project direction"]
    case .boundaryOnly:
        return []
    }
}

private func restrictedArtifactFindings(
    _ artifacts: [BootArtifactDescriptor],
    preferences: ARM64VizPreferences
) -> [String] {
    let deniedSuffixes = preferences.proprietaryGuests.deniedIdentifierSuffixes.map { $0.lowercased() }
    let deniedTerms = preferences.proprietaryGuests.deniedIdentifierTerms.map { $0.lowercased() }

    return artifacts.flatMap { artifact -> [String] in
        var findings: [String] = []
        let name = artifact.name.lowercased()

        if artifact.kind == .restrictedPackage {
            findings.append("\(artifact.name) is a restricted package type")
        }

        for suffix in deniedSuffixes where name.hasSuffix(suffix) {
            findings.append("\(artifact.name) ends with denied suffix \(suffix)")
        }

        for term in deniedTerms where name.contains(term) {
            findings.append("\(artifact.name) contains denied term '\(term)'")
        }

        return findings
    }
}
