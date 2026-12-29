#!/usr/bin/env python3
"""Acquire pinned Kernarium inputs and stage Pinecone native-kernel manifests."""
import argparse
import hashlib
import json
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

LOCK = json.loads(Path(__file__).with_name('upstream.json').read_text())


def digest(path):
    result = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            result.update(chunk)
    return result.hexdigest()


CPU_MARKER = b'Pinecone Alpine C userspace interpreter v2; '
CAPABILITY_PROFILE = 'alpine-a64-crc32-sha256'


def cpu_source_hashes():
    root = Path(__file__).resolve().parents[2]
    native_sources = root / 'Dependencies/Pinecone64/Sources/ARM64VizNative'
    tooling = root / 'scripts/native-kernel'
    sources = [
        tooling / 'c-engine-adapter.cpp',
        tooling / 'raster-abi.h',
        tooling / 'c-dispatch-codegen.cmake',
        *sorted(tooling.glob('*.hpp')),
        tooling / 'native-interpreter-only.patch',
        tooling / 'native-interpreter-api-stubs.patch',
        tooling / 'native-c-engine.patch',
        tooling / 'native-guard-views.patch',
        tooling / 'native-execution-revocation.patch',
        tooling / 'adaptive-dispatch.patch',
        *sorted(native_sources.rglob('*.h')),
        *sorted(native_sources.rglob('*.inc')),
        *sorted(native_sources.glob('*.c')),
    ]
    return {str(path.relative_to(root)): digest(path) for path in sources}


def verify_ios_stage(args):
    # Compare each selected slice to the checkout, even on Macs with just one SDK staged.
    stage = args.stage / args.slice
    peer = args.stage / ('device' if args.slice == 'simulator' else 'simulator')
    platform = 'IOS' if args.slice == 'device' else 'IOSSIMULATOR'
    receipt = json.loads((stage / 'framework-provenance.json').read_text())
    cpu = json.loads((stage / 'cpu-build.json').read_text())
    if receipt.get('platform') != platform or receipt.get('upstreamRevision') != LOCK['revision']:
        raise ValueError(f'Restage {stage} for {platform} using the pinned runtime')
    current = cpu_source_hashes()
    recorded = cpu.get('sourceSHA256')
    if not isinstance(recorded, dict):
        raise ValueError(f'Invalid interpreter build receipt in {stage}. Rebuild the native frameworks')
    if recorded != current:
        changed = sorted(path for path in current.keys() | recorded.keys()
                         if current.get(path) != recorded.get(path))
        files = ', '.join(Path(path).name for path in changed[:4])
        if len(changed) > 4:
            files += f' and {len(changed) - 4} more'
        raise ValueError(f'Stale interpreter in {stage} (changed inputs: {files}). '
                         'Rebuild the native frameworks using Apps/iOS/MobileOSHost/README.md')
    if not receipt.get('kernelSHA256'):
        raise ValueError(f'Missing Linux kernel fingerprint in {stage}. Rebuild the native iOS runtimes')
    other = peer / 'framework-provenance.json'
    if other.is_file() and json.loads(other.read_text()).get('kernelSHA256') != receipt['kernelSHA256']:
        raise ValueError('Simulator and device use different Linux kernels. Rebuild both from one kernel bundle')
    names = {'KRuntime_6_18_4K', 'MesaEGL', 'MesaGallium'}
    if args.slice == 'device':
        names.add('KosmicKrisp')
    if {f.stem for f in (stage / 'frameworks').glob('*.framework')} != names:
        raise ValueError(f'Incomplete or unexpected {platform} frameworks in {stage}')
    for name in sorted(names):
        binary = stage / 'frameworks' / (name + '.framework') / name
        sha = digest(binary)
        if sha != receipt['frameworks'][name]['sha256'] or (
                name == 'KRuntime_6_18_4K' and sha != cpu['runtimeSHA256']):
            raise ValueError(f'Framework does not match staging receipt: {binary}')


def native_generation_capacity():
    policy = Path(__file__).with_name('c-engine-generation-policy.hpp')
    return int(re.search(r'^#define PINECONE_NATIVE_GENERATION_CAPACITY (\d+)$',
                         policy.read_text(), re.MULTILINE).group(1))


def verify_runtime(path):
    """Require the Alpine C engine and the checked-in generation policy."""
    capacity = native_generation_capacity()
    marker = CPU_MARKER + f'Pinecone native generation policy v1 capacity={capacity}\0'.encode()
    retired = (b'Pinecone CPU: initialized native-UML userspace adapter',
               b'darwin_uml_pinecone_enter_guest', b'avz_user_cpu_run')
    found = False
    tail = b''
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            data = tail + chunk
            if any(old in data for old in retired):
                raise ValueError(f'{path} contains a retired CPU adapter')
            found |= marker in data
            tail = data[1 - len(marker):]
    if not found:
        raise ValueError(f'{path} requires a rebuild with the current Pinecone Alpine C engine')
    return capacity


def verify_runtime_command(args):
    runtime = args.runtime.resolve(strict=True)
    verify_runtime(runtime)
    print(f'Verified Pinecone Alpine C runtime: {runtime}')


def source(args):
    destination = args.destination.resolve()
    if destination.exists():
        revision = subprocess.check_output(['git', '-C', str(destination), 'rev-parse', 'HEAD'], text=True).strip()
        if revision != LOCK['revision']:
            raise ValueError(f'{destination} has revision {revision}; expected {LOCK["revision"]}')
    else:
        destination.parent.mkdir(parents=True, exist_ok=True)
        temporary = Path(tempfile.mkdtemp(prefix=f'.{destination.name}-', dir=destination.parent))
        try:
            subprocess.run(['git', 'init', str(temporary)], check=True)
            subprocess.run(['git', '-C', str(temporary), 'remote', 'add', 'origin', LOCK['repository']], check=True)
            subprocess.run(['git', '-C', str(temporary), 'fetch', '--depth', '1', 'origin', LOCK['revision']], check=True)
            subprocess.run(['git', '-C', str(temporary), 'checkout', '--detach', LOCK['revision']], check=True)
            temporary.rename(destination)
        finally:
            if temporary.exists():
                shutil.rmtree(temporary)
    print(destination)


def copy_guest_file(source_path, destination_path):
    # APFS clones keep large sparse guest disks cheap and preserve source state.
    if sys.platform == 'darwin':
        result = subprocess.run(['cp', '-c', '-p', str(source_path), str(destination_path)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if result.returncode == 0:
            return str(destination_path)
    return shutil.copy2(source_path, destination_path)


def stage(args):
    if args.state_identifier is not None and not re.fullmatch(r'[A-Za-z0-9_-]{1,64}', args.state_identifier):
        raise ValueError('state identifier must contain 1–64 ASCII letters, digits, underscores or hyphens')
    destination = args.destination.resolve()
    if destination.exists():
        raise ValueError(f'stage destination already exists: {destination}')
    runtime = args.runtime.resolve(strict=True)
    if not runtime.is_file():
        raise ValueError('--runtime must name the framework executable')
    verify_runtime(runtime)
    # Kernarium selects the Linux root filesystem type from the suffix.
    # A raw ext4 base must be immutable, while the overlay stays writable.
    extension = args.rootfs.suffix.lower()
    rootfs_name = 'rootfs' + (extension if extension in ('.ext4', '.erofs') else '.img')
    inputs = {
        'rootfsPath': (args.rootfs.resolve(strict=True), rootfs_name),
        'overlayPath': (args.overlay.resolve(strict=True), 'overlay.img'),
    }
    for path, _ in inputs.values():
        if not path.is_file():
            raise ValueError(f'Alpine requires a regular file at {path}')
    if args.rootfs.samefile(args.overlay):
        raise ValueError('Alpine requires distinct rootfs and overlay images')
    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = Path(tempfile.mkdtemp(prefix=f'.{destination.name}-', dir=destination.parent))
    try:
        runtime_path = str(runtime)
        if not args.absolute_runtime_path and runtime.parent.suffix == '.framework':
            runtime_path = f'{runtime.parent.name}/{runtime.name}'
        manifest = {'schemaVersion': 1, 'upstreamRevision': LOCK['revision'], 'guest': args.guest,
                    'runtimeExecutablePath': runtime_path}
        if args.state_identifier is not None:
            manifest['stateIdentifier'] = args.state_identifier
        receipt = {'upstreamRevision': LOCK['revision'], 'runtimeAPIVersion': LOCK['runtimeAPIVersion'],
                   'runtimeSHA256': digest(runtime), 'files': {}}
        for key, (path, name) in inputs.items():
            target = temporary / name
            copy_guest_file(path, target)
            if name.endswith('.ext4'):
                target.chmod(0o444)
            manifest[key] = name
            receipt['files'][name] = digest(target)
        (temporary / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        (temporary / 'provenance.json').write_text(json.dumps(receipt, indent=2) + '\n')
        temporary.rename(destination)
    finally:
        if temporary.exists():
            shutil.rmtree(temporary)
    print(destination / 'manifest.json')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    checkout = commands.add_parser('source', help='Check out the pinned upstream source')
    checkout.add_argument('destination', type=Path)
    checkout.set_defaults(action=source)
    validation = commands.add_parser('verify-runtime', help='Verify the Alpine C engine and generation policy without staging images')
    validation.add_argument('runtime', type=Path)
    validation.set_defaults(action=verify_runtime_command)
    ios = commands.add_parser('verify-ios-stage', help='Check the staged SDK against Pinecone64 and the other SDK')
    ios.add_argument('stage', type=Path)
    ios.add_argument('slice', choices=('simulator', 'device'))
    ios.set_defaults(action=verify_ios_stage)
    staging = commands.add_parser('stage', help='Copy compatible guest inputs and write a discovery manifest')
    staging.add_argument('--guest', default='alpine', choices=('alpine',))
    staging.add_argument('--runtime', required=True, type=Path)
    staging.add_argument('--absolute-runtime-path', action='store_true',
                         help='Keep the local executable path for a macOS experiment')
    staging.add_argument('--rootfs', required=True, type=Path)
    staging.add_argument('--overlay', required=True, type=Path)
    staging.add_argument('--state-identifier', help='Isolate persistent state under this image identifier')
    staging.add_argument('destination', type=Path)
    staging.set_defaults(action=stage)
    args = parser.parse_args()
    try:
        args.action(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        # Xcode otherwise shows only the generic PhaseScriptExecution failure.
        parser.exit(1, f'error: {error}\n')


if __name__ == '__main__':
    main()
