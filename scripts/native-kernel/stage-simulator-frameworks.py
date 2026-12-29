#!/usr/bin/env python3
"""Stage the native runtime and Metal dependencies for one Apple SDK."""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

from artifacts import CAPABILITY_PROFILE, LOCK, digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', required=True, type=Path)
    parser.add_argument('--runtime', required=True, type=Path)
    parser.add_argument('--gpu-prefix', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--platform', choices=('simulator', 'device'), default='simulator')
    parser.add_argument('--kernel', type=Path, help='Linux artifact directory used by CMake')
    args = parser.parse_args()
    source = args.source.resolve(strict=True)
    revision = subprocess.check_output(['git', '-C', str(source), 'rev-parse', 'HEAD'], text=True).strip()
    if revision != LOCK['revision']:
        raise ValueError('upstream revision does not match the checked-in lock')
    device = args.platform == 'device'
    platform = 'IOS' if device else 'IOSSIMULATOR'
    graphics = ['MesaEGL', 'MesaGallium']
    if device:
        graphics.append('KosmicKrisp')
    frameworks = [args.runtime] + [args.gpu_prefix / 'Frameworks' / f'{name}.framework'
                                  for name in graphics]
    receipts = {}
    for framework in frameworks:
        binary = framework / framework.stem
        build = subprocess.check_output(['xcrun', 'vtool', '-show-build', str(binary)], text=True)
        if set(re.findall(r'^\s*platform\s+(\w+)', build, re.MULTILINE)) != {platform}:
            raise ValueError(f'{binary} is not a {platform} framework')
        manifest = source / 'Kernarium/PrivacyManifests' / (
            'KRuntime.xcprivacy' if framework == args.runtime else f'{framework.stem}.xcprivacy')
        if not manifest.is_file():
            raise ValueError(f'missing privacy manifest: {manifest}')
        receipts[framework.stem] = {'sha256': digest(binary), 'privacyManifest': str(manifest)}
    kernel_hash = digest(args.kernel / 'kernel/vmlinux') if args.kernel else None
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    destination = output / 'frameworks'
    # A fresh output avoids mixing arbitrary previous frameworks into a build.
    # Existing output is left untouched until every input passes validation.
    with tempfile.TemporaryDirectory(prefix='.ios-frameworks-', dir=output) as scratch:
        cpu_receipt = Path(scratch) / 'cpu-build.json'
        subprocess.run([sys.executable, str(Path(__file__).with_name('record-cpu-build.py')),
                        str(args.runtime / args.runtime.stem),
                        '--output', str(cpu_receipt)], check=True)
        generation_policy = json.loads(cpu_receipt.read_text()).get('nativeGenerationPolicy')
        stage = Path(scratch) / 'frameworks'
        stage.mkdir()
        for framework in frameworks:
            target = stage / framework.name
            shutil.copytree(framework, target, symlinks=True)
            manifest = receipts[framework.stem]['privacyManifest']
            shutil.copyfile(manifest, target / 'PrivacyInfo.xcprivacy')
        if destination.exists():
            shutil.rmtree(destination)
        stage.rename(destination)
        shutil.copyfile(cpu_receipt, output / 'cpu-build.json')
    dsym = args.runtime.with_suffix('.framework.dSYM')
    if dsym.is_dir():
        target = output / 'debug-symbols' / dsym.name
        target.parent.mkdir(exist_ok=True)
        shutil.copytree(dsym, target, symlinks=True, dirs_exist_ok=True)
    (output / 'framework-provenance.json').write_text(json.dumps(
        {'upstreamRevision': revision, 'platform': platform, 'kernelSHA256': kernel_hash,
         'cpu': 'c', 'capabilityProfile': CAPABILITY_PROFILE, 'nativeGenerationPolicy': generation_policy, 'frameworks': receipts}, indent=2) + '\n')
    print(destination)


if __name__ == '__main__':
    main()
