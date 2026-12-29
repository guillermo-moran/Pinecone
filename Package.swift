// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "Pinecone",
    platforms: [.macOS(.v13), .iOS(.v17)],
    products: [
        .library(name: "PineconeNativeKernel", targets: ["PineconeNativeKernel"]),
        .executable(name: "arm64viz", targets: ["arm64viz"])
    ],
    dependencies: [.package(path: "Dependencies/Canopy")],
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
        .executableTarget(
            name: "arm64viz",
            dependencies: [.product(name: "Canopy", package: "Canopy")]
        ),
        .testTarget(name: "PineconeHostTests")
    ]
)
