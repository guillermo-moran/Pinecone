#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise Alpine staging and app embedding without a kernel or a guest disk."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from types import SimpleNamespace

from artifacts import CPU_MARKER, LOCK, cpu_source_hashes, digest, native_generation_capacity, verify_ios_stage

HERE = Path(__file__).resolve().parent
STAGER = HERE / "artifacts.py"
EMBED = HERE.parents[1] / "Apps/iOS/MobileOSHost/scripts/embed-native-kernel.py"


class AlpineArtifactsTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.base = self.root / "base.ext4"
        self.overlay = self.root / "overlay"
        self.base.write_bytes(b"sample base")
        self.overlay.write_bytes(b"sample overlay")
        self.runtime = self.root / "Frameworks/Test.framework/Test"
        self.runtime.parent.mkdir(parents=True)
        self.marker = CPU_MARKER + f"Pinecone native generation policy v1 capacity={native_generation_capacity()}".encode()
        self.runtime.write_bytes(self.marker + b"\0")
        self.guest = self.root / "NativeKernel/alpine"

    def stage(self, *options):
        return subprocess.run(
            [sys.executable, STAGER, "stage", "--runtime", self.runtime,
             "--rootfs", self.base, "--overlay", self.overlay, *options, self.guest],
            capture_output=True, text=True,
        )

    def test_xcode_requires_common_disks_and_sdk_specific_frameworks(self):
        # Exercise the Xcode entry point against an isolated repository layout.
        script = self.root / "Apps/iOS/MobileOSHost/scripts/embed-native-kernel.sh"
        script.parent.mkdir(parents=True)
        script.write_bytes(EMBED.with_suffix(".sh").read_bytes())
        script.with_suffix(".py").write_text(
            "import os, json\n"
            "print(json.dumps([os.getenv('PINECONE_NATIVE_KERNEL_ASSETS'), "
            "os.getenv('PINECONE_NATIVE_KERNEL_FRAMEWORKS')]))\n"
        )
        verifier = self.root / "scripts/native-kernel/artifacts.py"
        verifier.parent.mkdir(parents=True)
        verifier.write_text(
            "import os, sys\n"
            "assert sys.argv[1] == 'verify-ios-stage'\n"
            "assert os.environ['PINECONE_NATIVE_KERNEL_FRAMEWORKS'] == "
            "os.path.join(sys.argv[2], sys.argv[3], 'frameworks')\n"
        )

        def run(platform, **overrides):
            env = {"PATH": os.environ["PATH"], "TARGET_BUILD_DIR": str(self.root / "output"),
                   "PLATFORM_NAME": platform, **overrides}
            return subprocess.run(["sh", script], env=env, capture_output=True, text=True)

        stage = self.root / ".build/alpine-native"
        self.assertNotEqual(run("iphonesimulator").returncode, 0)
        (stage / "NativeKernel/alpine").mkdir(parents=True)
        (stage / "NativeKernel/alpine/manifest.json").write_text("{}")
        for sdk, name in [("iphonesimulator", "simulator"), ("iphoneos", "device")]:
            self.assertNotEqual(run(sdk).returncode, 0)
            frameworks = stage / name / "frameworks"
            frameworks.mkdir(parents=True)
            result = run(sdk)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout), [str(stage / "NativeKernel"), str(frameworks)])
        custom = run("iphoneos", PINECONE_NATIVE_KERNEL_ASSETS="custom",
                     PINECONE_NATIVE_KERNEL_FRAMEWORKS="manual")
        self.assertEqual(json.loads(custom.stdout), ["custom", "manual"])

    def test_device_rejects_inconsistent_builds(self):
        args = SimpleNamespace(stage=self.root, slice="device")
        stage = self.root / "device"
        frameworks = {}
        for name in ("KRuntime_6_18_4K", "MesaEGL", "MesaGallium", "KosmicKrisp"):
            binary = stage / "frameworks" / (name + ".framework") / name
            binary.parent.mkdir(parents=True)
            binary.write_bytes(name.encode())
            frameworks[name] = {"sha256": digest(binary)}
        receipt = dict(platform="IOS", upstreamRevision=LOCK["revision"],
                       kernelSHA256="shared", frameworks=frameworks)
        (stage / "framework-provenance.json").write_text(json.dumps(receipt))
        cpu = dict(sourceSHA256=cpu_source_hashes(), runtimeSHA256=frameworks["KRuntime_6_18_4K"]["sha256"])
        (stage / "cpu-build.json").write_text(json.dumps(cpu))
        peer = self.root / "simulator/framework-provenance.json"
        peer.parent.mkdir()
        peer.write_text(json.dumps(dict(kernelSHA256="old")))
        with self.assertRaisesRegex(ValueError, "different Linux kernels"):
            verify_ios_stage(args)
        peer.write_text(json.dumps(dict(kernelSHA256="shared")))
        verify_ios_stage(args)
        sources = dict(cpu["sourceSHA256"])
        changed = next(iter(sources))
        sources[changed] = "previous"
        (stage / "cpu-build.json").write_text(json.dumps(dict(cpu, sourceSHA256=sources)))
        result = subprocess.run([sys.executable, STAGER, "verify-ios-stage", self.root, "device"],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(result.stderr.startswith("error: Stale interpreter"), result.stderr)
        self.assertIn(Path(changed).name, result.stderr)
        (stage / "cpu-build.json").write_text(json.dumps(cpu))
        binary.write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "does not match"):
            verify_ios_stage(args)
        binary.parent.rename(stage / "missing")
        with self.assertRaisesRegex(ValueError, "Incomplete"):
            verify_ios_stage(args)

    def test_ext4_staging_preserves_type_and_only_seals_copy(self):
        original_mode = self.base.stat().st_mode
        result = self.stage()
        self.assertEqual(result.returncode, 0, result.stderr)
        manifest = json.loads((self.guest / "manifest.json").read_text())
        self.assertEqual(manifest["guest"], "alpine")
        self.assertEqual(manifest["runtimeExecutablePath"], "Test.framework/Test")
        staged = self.guest / manifest["rootfsPath"]
        self.assertEqual(staged.suffix, ".ext4")
        self.assertEqual(staged.stat().st_mode & 0o222, 0)
        self.assertEqual(self.base.stat().st_mode, original_mode)
        self.assertEqual(staged.read_bytes(), self.base.read_bytes())
        self.assertEqual((self.guest / manifest["overlayPath"]).read_bytes(), self.overlay.read_bytes())

    def test_rejects_runtime_without_current_cpu(self):
        for content in (b"old runtime", self.marker + b"0\0"):
            with self.subTest(content=content):
                self.runtime.write_bytes(content)
                result = self.stage()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Pinecone Alpine C engine", result.stderr)
                self.assertFalse(self.guest.exists())

    def test_rejects_unsupported_guest_and_reused_base(self):
        self.assertNotEqual(self.stage("--guest", "other").returncode, 0)
        self.overlay = self.base
        self.assertNotEqual(self.stage().returncode, 0)
        self.assertFalse(self.guest.exists())

    @unittest.skipUnless(sys.platform == "darwin", "iOS Simulator SDK required")
    def test_embed_and_remove_only_owned_resources(self):
        subprocess.run(
            ["xcrun", "--sdk", "iphonesimulator", "clang", "-target", "arm64-apple-ios17.0-simulator",
             "-dynamiclib", "-x", "c", "-", "-o", self.runtime],
            input=f'const char pinecone_c_engine_identity[] = "{self.marker.decode()}";', text=True, check=True,
        )
        # Dependency frameworks must have the right platform but contain no CPU.
        dependency = self.runtime.parents[1] / "Other.framework/Other"
        dependency.parent.mkdir()
        subprocess.run(
            ["xcrun", "--sdk", "iphonesimulator", "clang", "-target", "arm64-apple-ios17.0-simulator",
             "-dynamiclib", "-x", "c", "-", "-o", dependency],
            input="int dependency(void) { return 1; }", text=True, check=True,
        )
        result = self.stage("--guest", "alpine")
        self.assertEqual(result.returncode, 0, result.stderr)
        target = self.root / "build"
        resources = target / "Pinecone.app/NativeKernel"
        receipts = resources / ".pinecone-embedded.json"
        (resources / "previous").mkdir(parents=True)
        (resources / "unowned").mkdir()
        (resources / "previous/.pinecone-native-kernel-owner").write_text("fixture")
        receipts.write_text(json.dumps({"schemaVersion": 1, "ownerToken": "fixture",
                                        "guests": ["previous", "unowned"]}))
        env = {**os.environ, "PLATFORM_NAME": "iphonesimulator", "CODE_SIGNING_ALLOWED": "NO",
               "TARGET_BUILD_DIR": str(target), "UNLOCALIZED_RESOURCES_FOLDER_PATH": "Pinecone.app",
               "FRAMEWORKS_FOLDER_PATH": "Pinecone.app/Frameworks",
               "PINECONE_NATIVE_KERNEL_ASSETS": str(self.guest.parent),
               "PINECONE_NATIVE_KERNEL_FRAMEWORKS": str(self.runtime.parents[1])}
        subprocess.run([sys.executable, EMBED], env=env, check=True)
        self.assertTrue((target / "Pinecone.app/Frameworks/Other.framework/Other").is_file())
        self.assertFalse((resources / "previous").exists())
        self.assertEqual((resources / "alpine/rootfs.ext4").read_bytes(), self.base.read_bytes())
        self.assertEqual(json.loads(receipts.read_text())["guests"], ["alpine"])
        # A framework could be replaced after assets were staged. Recheck
        # just before embedding and preserve the previous good copy on error.
        installed = target / "Pinecone.app/Frameworks/Test.framework/Test"
        original = installed.read_bytes()
        self.runtime.write_bytes(dependency.read_bytes())
        stale = subprocess.run([sys.executable, EMBED], env=env, capture_output=True, text=True)
        self.assertNotEqual(stale.returncode, 0)
        self.assertIn("Pinecone Alpine C engine", stale.stderr)
        self.assertEqual(installed.read_bytes(), original)
        del env["PINECONE_NATIVE_KERNEL_ASSETS"], env["PINECONE_NATIVE_KERNEL_FRAMEWORKS"]
        subprocess.run([sys.executable, EMBED], env=env, check=True)
        self.assertTrue((resources / "unowned").exists())
        self.assertFalse((resources / "alpine").exists())
        self.assertFalse((target / "Pinecone.app/Frameworks/Test.framework").exists())


if __name__ == "__main__":
    unittest.main()
