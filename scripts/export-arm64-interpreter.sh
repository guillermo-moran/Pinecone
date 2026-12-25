#!/usr/bin/env bash
# Create a self-contained Swift package from the same sources the VM builds.
set -euo pipefail
if [[ $# != 1 || -z "$1" ]]; then
    echo "Usage: $0 NEW_PACKAGE_DIRECTORY" >&2
    exit 2
fi
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
out="$1"
# Refuse to merge into an earlier export or overwrite local edits.
mkdir -- "$out"
mkdir -p "$out/Sources/ARM64Interpreter" "$out/Tests/ARM64InterpreterTests"
cp "$root"/Sources/ARM64Interpreter/*.swift "$out/Sources/ARM64Interpreter/"
cp "$root"/Tests/ARM64InterpreterTests/*.swift "$out/Tests/ARM64InterpreterTests/"
cp "$root/docs/arm64-interpreter.md" "$out/README.md"
native="$root/Sources/ARM64VizNative"
dest="$out/Sources/ARM64VizNative"
mkdir -p "$dest/ace" "$dest/include"
cp "$native"/*.c "$native"/*.h "$native"/*.inc "$dest/"
cp "$native"/ace/*.h "$native"/ace/*.inc "$dest/ace/"
cp "$native"/include/*.h "$dest/include/"
cat >"$out/Package.swift" <<'MANIFEST'
// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "ARM64Interpreter",
    platforms: [.macOS(.v13), .iOS(.v17)],
    products: [
        .library(name: "ARM64Interpreter", targets: ["ARM64Interpreter"])
    ],
    targets: [
        .target(name: "ARM64VizNative"),
        .target(name: "ARM64Interpreter", dependencies: ["ARM64VizNative"]),
        .testTarget(name: "ARM64InterpreterTests", dependencies: ["ARM64Interpreter"])
    ]
)
MANIFEST
printf 'Created %s\n' "$out"
