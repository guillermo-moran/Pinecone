// swift-tools-version: 5.9
import PackageDescription

let package = Package(name: "InputFrameAttributionRegression", targets: [
    .target(name: "Canopy"),
    .testTarget(name: "CanopyTests", dependencies: ["Canopy"])
])
