// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "arm64viz",
    platforms: [
        .macOS(.v13),
        .iOS(.v17)
    ],
    products: [
        .library(name: "ARM64VizCore", targets: ["ARM64VizCore"]),
        .library(name: "PineconeNativeKernel", targets: ["PineconeNativeKernel"]),
        .executable(name: "arm64viz", targets: ["arm64viz"])
    ],
    dependencies: [
        .package(path: "Dependencies/Pinecone64")
    ],
    targets: [
        .target(name: "PineconeUMLBridge"),
        .target(
            name: "PineconeNativeKernel",
            dependencies: ["PineconeUMLBridge"]
        ),
        .testTarget(
            name: "PineconeNativeKernelTests",
            dependencies: ["PineconeNativeKernel", "PineconeUMLBridge"]
        ),
        .target(name: "ARM64VizDevices"),
        .target(
            name: "ARM64VizCore",
            dependencies: [
                .product(name: "ARM64Interpreter", package: "Pinecone64"),
                "ARM64VizDevices"
            ]
        ),
        .executableTarget(
            name: "arm64viz",
            dependencies: ["ARM64VizCore"]
        ),
        .testTarget(
            name: "ARM64VizCoreTests",
            dependencies: [
                "ARM64VizCore", "ARM64VizDevices",
                .product(name: "ARM64Interpreter", package: "Pinecone64")
            ]
        )
    ]
)
