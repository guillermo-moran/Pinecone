"""Build the production CLI or iOS app for LLVM profile training/evaluation."""
import argparse
import json
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]


def run(command):
    print(' '.join(str(word) for word in command), flush=True)
    subprocess.run(command, cwd=ROOT, check=True)


def experiment_package(out, flags, product):
    # Keep unsafe experimental flags confined to a private package copy.
    package = out / 'source'
    package.mkdir()
    manifest = (ROOT / 'Package.swift').read_text()
    native = '.target(name: "ARM64VizNative")'
    if manifest.count(native) != 1:
        raise SystemExit('Native package settings changed; inspect Package.swift before building.')
    settings = f'.target(name: "ARM64VizNative", cSettings: [.unsafeFlags({json.dumps(flags, ensure_ascii=False)})])'
    (package / 'Package.swift').write_text(manifest.replace(native, settings))
    for name in ('Sources', 'Tests'):
        shutil.copytree(ROOT / name, package / name)
    if product != 'cli':
        app = Path('Apps/iOS/MobileOSHost')
        shutil.copytree(ROOT / app, package / app, ignore=shutil.ignore_patterns('xcuserdata'))
        for name in ('artifacts', 'scripts', '.build'):
            (package / name).symlink_to(ROOT / name, target_is_directory=True)
    return package


def check_native_flags(out, flags):
    # Native SwiftPM writes llbuild's argv into release.yaml. SwiftBuild/Xcode
    # put the same arguments in compiler response files for the Clang target.
    build = out / 'build'
    evidence = {}
    for path in build.rglob('*-common-args.resp'):
        if 'ARM64VizNative' in str(path):
            evidence[str(path.relative_to(out))] = shlex.split(path.read_text())
    if not evidence:
        for path in build.rglob('release.yaml'):
            for line in path.read_text().splitlines():
                if line.startswith('    args: [') and '/ARM64VizNative.c"' in line:
                    evidence[str(path.relative_to(out))] = json.loads(line.partition('args: ')[2])
    if not evidence:
        raise SystemExit('Missing native compile evidence. See build.log.')
    for path, argv in evidence.items():
        optimizations = [arg for arg in argv if re.fullmatch('-O(?:[0-3sz]|fast)', arg)]
        if not optimizations or optimizations[-1] != flags[0] or any(flag not in argv for flag in flags):
            raise SystemExit(f'{path} did not compile the requested variant: {argv}')
    (out / 'native-compile.json').write_text(json.dumps(evidence, indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest='action', required=True)
    merge = actions.add_parser('merge')
    merge.add_argument('output', type=Path)
    merge.add_argument('raw', nargs='+', type=Path)
    build = actions.add_parser('build')
    build.add_argument('product', choices=['cli', 'ios', 'simulator'])
    build.add_argument('mode', choices=['O2', 'O3', 'LTO', 'train', 'PGO'])
    build.add_argument('output', type=Path, help='new build directory')
    build.add_argument('--profile', type=Path)
    build.add_argument('--team', help='Apple Development Team for a device build')
    args = parser.parse_args()
    if args.action == 'merge':
        exe = ['xcrun', 'llvm-profdata'] if sys.platform == 'darwin' else ['llvm-profdata']
        run([*exe, 'merge', '-o', args.output.resolve(), *(file.resolve(strict=True) for file in args.raw)])
        return
    if (args.profile is not None) != (args.mode == 'PGO'):
        parser.error('--profile is required exactly for PGO builds')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    optimize = '-O2' if args.mode == 'O2' else '-O3'
    cflags = [optimize]
    if args.mode == 'train':
        cflags += ['-fprofile-instr-generate', '-fprofile-update=atomic']
    if args.profile:
        cflags.append(f'-fprofile-instr-use={args.profile.resolve(strict=True)}')
    if args.mode == 'LTO':
        cflags.append('-flto')
    package = experiment_package(out, cflags, args.product)
    if args.product == 'cli':
        cmd = ['swift', 'build', '--build-system', 'native', '--configuration', 'release', '--product', 'arm64viz',
               '--scratch-path', str(out / 'build'), '-v']
        if args.mode == 'train':
            # Ask swift-driver to link the target-specific compiler-rt profile
            # library. Swift modules are instrumented too for the training run.
            cmd += ['-Xswiftc', '-profile-generate']
        if args.mode == 'LTO':
            # Pass -flto to the clang link driver through swiftc.
            cmd += ['-Xswiftc', '-Xclang-linker', '-Xswiftc', '-flto']
    else:
        device = args.product == 'ios'
        cmd = ['xcodebuild', '-project', 'Apps/iOS/MobileOSHost/MobileOSHost.xcodeproj',
               '-scheme', 'MobileOSHost', '-configuration', 'Release', '-derivedDataPath', str(out / 'build'),
               '-destination', 'generic/platform=iOS' if device else 'generic/platform=iOS Simulator']
        if args.mode == 'train':
            cmd += ['SWIFT_ACTIVE_COMPILATION_CONDITIONS=$(inherited) PINECONE_PGO_TRAINING',
                    'OTHER_SWIFT_FLAGS=$(inherited) -profile-generate',
                    'OTHER_LDFLAGS=$(inherited) -fprofile-instr-generate']
        if args.mode == 'LTO':
            cmd += ['LLVM_LTO=YES', 'OTHER_LDFLAGS=$(inherited) -flto']
        if args.team:
            cmd.append('DEVELOPMENT_TEAM=' + args.team)
        cmd.append('build')
    metadata = dict(command=cmd, platform=platform.platform(), compiler=subprocess.check_output(
        ['xcrun', 'clang', '--version'] if sys.platform == 'darwin' else ['clang', '--version'], text=True))
    (out / 'toolchain.json').write_text(json.dumps(metadata, indent=2) + '\n')
    with (out / 'build.log').open('w') as log:
        result = subprocess.run(cmd, cwd=package, stdout=log, stderr=subprocess.STDOUT)
    if result.returncode:
        raise SystemExit(f'build failed; see {out / "build.log"}')
    check_native_flags(out, cflags)
    if args.product == 'cli':
        binaries = [p for p in (out / 'build').rglob('arm64viz') if p.is_file() and p.parent.name == 'release']
        if len(binaries) != 1:
            raise SystemExit(f'Could not identify one release executable: {binaries}')
        print(binaries[0])
    else:
        print(out / 'build/Build/Products')


if __name__ == '__main__':
    main()
