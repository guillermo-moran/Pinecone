#!/usr/bin/env python3
"""Report the pinned iOS runtime inputs without modifying or fetching them."""
import argparse
import json
import os
from pathlib import Path
import subprocess

from artifacts import LOCK, digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('kernel', type=Path)
    parser.add_argument('--platform', choices=('simulator', 'device'), default='simulator')
    args = parser.parse_args()
    source = args.source.resolve()
    missing = []
    try:
        revision = subprocess.check_output(
            ['git', '-C', str(source), 'rev-parse', 'HEAD'], text=True).strip()
        if revision != LOCK['revision']:
            missing.append('pinned upstream revision ' + LOCK['revision'])
    except subprocess.CalledProcessError:
        missing.append('pinned upstream checkout')
    try:
        descriptor = json.loads((args.kernel / 'kernel-artifact.json').read_text())
        if (descriptor['abi']['version'] != LOCK['kernelBridgeABIVersion'] or
                descriptor['abi']['fingerprint'] != LOCK['kernelBridgeABIFingerprint'] or
                descriptor['family'] != 'mainline-6.18' or descriptor['slice'] != 'arm64' or
                descriptor['page_size'] != 4096):
            missing.append('compatible mainline Linux 6.18 / arm64 / 4 KiB kernel ABI')
        if not any(entry['path'] == 'kernel/vmlinux' for entry in descriptor['inventory']):
            missing.append('kernel/vmlinux in kernel artifact inventory')
        for entry in descriptor['inventory']:
            path = args.kernel / entry['path']
            if not path.is_file() or path.stat().st_size != entry['size']:
                missing.append(str(path))
    except (OSError, KeyError, ValueError):
        missing.append(str(args.kernel / 'kernel-artifact.json'))
    # Match the release selected by Kernarium's BootBase.cmake. A locally
    # assembled Alpine archive has its own pin, independent of the starter.
    descriptor = source / 'tools/rootfs/boot-ramdisk/accepted-aarch64.env'
    boot = LOCK['linuxBootBase']
    if descriptor.is_file() and "UML_BOOT_BASE_RELEASE='pinecone-alpine-r1'" in descriptor.read_text().splitlines():
        boot = LOCK['alpineBootBase']
    archive = Path(os.environ.get('UML_BOOT_BASE_ARCHIVE') or source / boot['path']).resolve()
    if not archive.is_file() or archive.stat().st_size != boot['size'] or digest(archive) != boot['sha256']:
        missing.append(f'accepted aarch64 Linux boot base at {archive}')
    gpu = Path(os.environ.get('UML_APPLE_GPU_DEPENDENCY_PREFIX',
        source / f'.build/dependencies/apple-gpu-vulkan-experiment/ios-{args.platform}-arm64'))
    network = Path(os.environ.get('UML_IOS_NETWORK_DEPENDENCY_PREFIX',
        source / f'.build/dependencies/ios-{args.platform}-arm64/network'))
    inputs = {
        gpu: ['lib/libepoxy.a', 'lib/libvirglrenderer.a', 'include/epoxy/egl.h',
              'include/virgl/virglrenderer.h', 'include/virgl/virgl_hw.h',
              'Frameworks/MesaEGL.framework/MesaEGL',
              'Frameworks/MesaGallium.framework/MesaGallium'],
        network: ['lib/libpcre2-8.a', 'lib/libffi.a', 'lib/libintl.a',
                  'lib/libglib-2.0.a', 'lib/libslirp.a',
                  'include/glib-2.0/glib.h', 'include/slirp/libslirp.h'],
    }
    if args.platform == 'device':
        inputs[gpu].append('Frameworks/KosmicKrisp.framework/KosmicKrisp')
    for prefix, files in inputs.items():
        missing.extend(str(prefix / file) for file in files if not (prefix / file).is_file())
    dependency_platform = 'ios' if args.platform == 'device' else 'ios-simulator'
    result = {'readyForConfigure': not missing, 'missing': missing,
              'gpuPrefix': str(gpu), 'networkPrefix': str(network),
              'bootBase': str(archive),
              'note': 'CMake verifies prefix provenance and kernel compatibility.',
              'restore': [
                  'dependencies/prepare.sh --product apple-gpu-vulkan-experiment',
                  'dependencies/prepare.sh --archive-manifest dependencies/llvm/archives.tsv',
                  'dependencies/prepare.sh --product ios-network',
                  f'dependencies/build-apple-gpu.sh --platform {dependency_platform}',
                  f'dependencies/build-ios-network.sh --platform {dependency_platform}']}
    print(json.dumps(result, indent=2))
    return 0 if not missing else 1


if __name__ == '__main__':
    raise SystemExit(main())
