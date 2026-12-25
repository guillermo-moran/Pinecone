// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "arm64viz",
    platforms: [
        .macOS(.v13),
        .iOS(.v17)
    ],
    products: [
        .library(name: "ARM64Interpreter", targets: ["ARM64Interpreter"]),
        .library(name: "ARM64VizCore", targets: ["ARM64VizCore"]),
        .library(name: "PineconeNativeKernel", targets: ["PineconeNativeKernel"]),
        .executable(name: "arm64viz", targets: ["arm64viz"])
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
        .target(name: "ARM64VizNative"),
        .target(name: "ARM64Interpreter", dependencies: ["ARM64VizNative"]),
        .testTarget(name: "ARM64InterpreterTests", dependencies: ["ARM64Interpreter"]),
        .target(name: "ARM64VizDevices"),
        .target(
            name: "ARM64VizCore",
            dependencies: ["ARM64Interpreter", "ARM64VizNative", "ARM64VizDevices"]
        ),
        .executableTarget(
            name: "arm64viz",
            dependencies: ["ARM64VizCore"]
        ),
        .testTarget(
            name: "ARM64VizCoreTests",
            dependencies: ["ARM64VizCore", "ARM64VizNative", "ARM64VizDevices"]
        )
    ]
)
