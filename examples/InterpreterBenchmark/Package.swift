// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "InterpreterBenchmark",
    platforms: [.macOS(.v13)],
    dependencies: [.package(name: "Pinecone", path: "../..")],
    targets: [
        .executableTarget(name: "InterpreterBenchmark", dependencies: [
            .product(name: "ARM64Interpreter", package: "Pinecone")
        ])
    ]
)
