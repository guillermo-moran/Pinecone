#!/usr/bin/env python3
"""Embed explicitly staged, platform-matched native kernel artifacts in Pinecone."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import uuid


def run(*arguments):
    subprocess.run(arguments, check=True)


def remove_previous(receipt_path, framework_destination, resources, keep_frameworks=(), keep_guests=()):
    if not receipt_path.is_file():
        return
    receipt = json.loads(receipt_path.read_text())
    token = receipt.get("ownerToken")
    if receipt.get("schemaVersion") != 1 or not isinstance(token, str):
        raise ValueError("Invalid previous Pinecone native kernel embedding receipt")
    names = receipt.get("frameworks", [])
    guests = receipt.get("guests", [])
    if not all(isinstance(name, str) and re.fullmatch(r"[A-Za-z0-9_.-]+\.framework", name) for name in names):
        raise ValueError("Invalid owned framework name in native kernel embedding receipt")
    # Receipts from older builds can own additional guest directories. Limit
    # removal to simple basenames with the matching per-build owner token.
    if not isinstance(guests, list) or not all(
        isinstance(guest, str) and re.fullmatch(r"[a-z][a-z0-9_-]*", guest) for guest in guests
    ):
        raise ValueError("Invalid owned guest name in native kernel embedding receipt")
    for parent, entries, keep in ((framework_destination, names, keep_frameworks),
                                  (resources, guests, keep_guests)):
        for name in entries:
            path = parent / name
            marker = path / ".pinecone-native-kernel-owner"
            if name not in keep and marker.is_file() and marker.read_text() == token:
                shutil.rmtree(path)


def main():
    build = Path(os.environ["TARGET_BUILD_DIR"])
    framework_destination = build / os.environ["FRAMEWORKS_FOLDER_PATH"]
    resources = build / os.environ["UNLOCALIZED_RESOURCES_FOLDER_PATH"] / "NativeKernel"
    receipt_path = resources / ".pinecone-embedded.json"
    asset_input = os.environ.get("PINECONE_NATIVE_KERNEL_ASSETS")
    framework_input = os.environ.get("PINECONE_NATIVE_KERNEL_FRAMEWORKS")
    if not asset_input and not framework_input:
        remove_previous(receipt_path, framework_destination, resources)
        if receipt_path.is_file():
            receipt_path.unlink()
        if resources.is_dir() and not any(resources.iterdir()):
            resources.rmdir()
        return
    if not asset_input or not framework_input:
        raise ValueError("Set both PINECONE_NATIVE_KERNEL_ASSETS and PINECONE_NATIVE_KERNEL_FRAMEWORKS")
    assets = Path(asset_input).resolve()
    frameworks = Path(framework_input).resolve()
    if not assets.is_dir() or not frameworks.is_dir():
        raise ValueError("Native kernel assets and sliced frameworks must both be staged directories")
    expected_platform = {"iphoneos": "IOS", "iphonesimulator": "IOSSIMULATOR"}.get(
        os.environ.get("PLATFORM_NAME")
    )
    if expected_platform is None:
        raise ValueError("Native kernel embedding supports iphoneos and iphonesimulator")
    staged_frameworks = sorted(frameworks.glob("*.framework"))
    if not staged_frameworks:
        raise ValueError("The native kernel framework directory contains no sliced frameworks")
    verifier = Path(__file__).resolve().parents[4] / "scripts/native-kernel/artifacts.py"
    # Check every transitive framework before changing the application bundle.
    for framework in staged_frameworks:
        binary = framework / framework.stem
        output = subprocess.check_output(
            ["xcrun", "vtool", "-show-build", str(binary)], text=True
        )
        platforms = set(re.findall(r"^\s*platform\s+(\w+)", output, re.MULTILINE))
        if platforms != {expected_platform}:
            raise ValueError(f"{framework.name} has platforms {sorted(platforms)}, expected {expected_platform}")
    guest = "alpine"
    manifest_path = assets / guest / "manifest.json"
    if not manifest_path.is_file():
        raise ValueError("No Alpine native kernel manifest is staged")
    manifest = json.loads(manifest_path.read_text())
    if manifest.get("schemaVersion") != 1 or manifest.get("guest") != guest:
        raise ValueError(f"Invalid Alpine native kernel manifest {manifest_path}")
    executable = Path(manifest["runtimeExecutablePath"])
    framework_name = executable.parent.name
    if framework_name not in {path.name for path in staged_frameworks}:
        raise ValueError(f"Runtime framework {framework_name} is absent from the staged frameworks")
    if not (frameworks / framework_name / executable.name).is_file():
        raise ValueError(f"Missing runtime executable {executable.name} in {framework_name}")
    run(sys.executable, str(verifier), "verify-runtime", str(frameworks / framework_name / executable.name))
    for field in ("rootfsPath", "overlayPath"):
        value = manifest.get(field)
        if not isinstance(value, str) or not value:
            raise ValueError(f"Missing staged {field}")
        relative = Path(value)
        resolved = (manifest_path.parent / relative).resolve()
        if relative.is_absolute() or not resolved.is_relative_to(manifest_path.parent.resolve()):
            raise ValueError(f"{field} must identify a file inside the staged guest directory")
        if not resolved.is_file():
            raise ValueError(f"Missing or invalid staged {field}: {resolved}")
        if field == "rootfsPath" and relative.suffix.lower() == ".ext4" and resolved.stat().st_mode & 0o222:
            raise ValueError("Stage a read-only Alpine ext4 root filesystem")
    manifest["runtimeExecutablePath"] = f"{framework_name}/{executable.name}"
    # The common guest image can be staged using either SDK. Record the
    # selected runtime before signing, independently of the original staging SDK.
    provenance_path = assets / guest / "provenance.json"
    if provenance_path.is_file():
        provenance = json.loads(provenance_path.read_text())
        runtime = frameworks / framework_name / executable.name
        with runtime.open("rb") as stream:
            checksum = hashlib.sha256()
            for chunk in iter(lambda: stream.read(1024 * 1024), b""):
                checksum.update(chunk)
        provenance["runtimeSHA256"] = checksum.hexdigest()
    framework_names = [path.name for path in staged_frameworks]
    guest_names = [guest]
    remove_previous(receipt_path, framework_destination, resources, framework_names, guest_names)
    token = json.loads(receipt_path.read_text())["ownerToken"] if receipt_path.is_file() else str(uuid.uuid4())
    framework_destination.mkdir(parents=True, exist_ok=True)
    resources.mkdir(parents=True, exist_ok=True)
    receipt_path.write_text(json.dumps({"schemaVersion": 1, "ownerToken": token,
                                      "frameworks": framework_names, "guests": guest_names}, indent=2) + "\n")
    for framework in staged_frameworks:
        destination = framework_destination / framework.name
        destination.mkdir(parents=True, exist_ok=True)
        (destination / ".pinecone-native-kernel-owner").write_text(token)
        run("rsync", "-a", "--sparse", "--delete", "--exclude=.pinecone-native-kernel-owner",
            f"{framework}/", f"{destination}/")
        if os.environ.get("CODE_SIGNING_ALLOWED") == "YES":
            run("codesign", "--force", "--sign", os.environ.get("EXPANDED_CODE_SIGN_IDENTITY") or "-", str(destination))
    destination = resources / guest
    destination.mkdir(parents=True, exist_ok=True)
    (destination / ".pinecone-native-kernel-owner").write_text(token)
    run("rsync", "-a", "--sparse", "--delete", "--exclude=.pinecone-native-kernel-owner",
        f"{assets / guest}/", f"{destination}/")
    if provenance_path.is_file():
        (destination / "provenance.json").write_text(json.dumps(provenance, indent=2) + "\n")
    (destination / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


if __name__ == "__main__":
    main()
