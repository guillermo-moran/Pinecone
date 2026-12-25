"""Build and time equivalent precompiled dispatch variants on the local host."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import re
import shutil
import statistics
import subprocess
import sys

HERE = Path(__file__).resolve().parent
CAPTURES = HERE.parents[2] / 'experiments/graphics-responsiveness/2026-10-29-baseline'


def tool(name):
    path = shutil.which(name)
    if not path and sys.platform == 'darwin':
        path = subprocess.check_output(['xcrun', '--find', name], text=True).strip()
    if not path:
        raise SystemExit(f'Missing tool: {name}')
    return path


def output(command, **kwargs):
    return subprocess.check_output([str(v) for v in command], text=True, **kwargs)


def tail_probe(out, cc, llvm_objdump, flags, target, preserve):
    name = f'{target}-tail' + ('-preserve-none' if preserve else '')
    obj = out / f'{name}.o'
    if preserve:
        flags = [*flags, '-DUSE_PRESERVE_NONE']
    command = [cc, *flags, '-Werror', '-O2', '-c', HERE / 'probe.c', '-o', obj]
    proc = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if proc.returncode:
        (out / f'{name}.log').write_text(proc.stdout)
        return False
    disassembly = output([llvm_objdump, '-d', obj])
    (out / f'{name}.dis').write_text(disassembly)
    # An indirect jump returns directly to the initial caller. Include PAC and
    # x86 spellings. Reject a lowered indirect call in the same tiny probe.
    branch = re.search(r'\b(?:br|braa?z?|brabz?)\s+x\d+|\bjmpq?\s+\*', disassembly)
    call = re.search(r'\b(?:blr\w*|bl|callq?)\s+', disassembly)
    return bool(branch and not call)


def corpus(files, destination):
    if files:
        with destination.open('w') as out:
            subprocess.run([sys.executable, HERE / 'corpus.py', *files], stdout=out, check=True)
    else:
        raise SystemExit('Provide a training and evaluation corpus for this workspace.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path, help='new results directory')
    parser.add_argument('--train', type=Path, help='two A64 hex words per line')
    parser.add_argument('--eval', type=Path, help='held-out two-word corpus')
    parser.add_argument('--rounds', type=int, default=200)
    parser.add_argument('--repeats', type=int, default=5)
    args = parser.parse_args()
    if not 1 <= args.rounds <= 1000000 or args.repeats < 1:
        parser.error('invalid rounds or repeats')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    train, held = out / 'train.words', out / 'eval.words'
    train_files = sorted(CAPTURES.glob('settings-hot-*.json'))
    eval_files = sorted(CAPTURES.glob('unlock-hot-*.json'))
    for supplied, path, defaults in ((args.train, train, train_files), (args.eval, held, eval_files)):
        if supplied:
            shutil.copyfile(supplied, path)
        else:
            corpus(defaults, path)
    hashes = [hashlib.sha256(p.read_bytes()).hexdigest() for p in (train, held)]
    if hashes[0] == hashes[1]:
        parser.error('training and evaluation inputs must be different')

    cc, cxx = tool(os.environ.get('CC', 'clang')), tool(os.environ.get('CXX', 'clang++'))
    objdump = tool('llvm-objdump')
    profdata = tool('llvm-profdata')
    report = dict(host=platform.platform(), machine=platform.machine(), compiler=output([cc, '--version']),
                  target=output([cc, '-dumpmachine']).strip(), rounds=args.rounds, repeats=args.repeats,
                  train_sha256=hashes[0], eval_sha256=hashes[1], probes={}, builds={}, samples=[])
    variants = {'dictionary': ('dictionary.c', []), 'switch': ('dispatch.c', []), 'goto': ('dispatch.c', ['-DTHREADED_GOTO']),
                'cpp': ('specialize.cpp', ['-std=c++17', '-fno-exceptions', '-fno-rtti'])}
    for preserve in (False, True):
        label = 'tail-preserve-none' if preserve else 'tail'
        ok = tail_probe(out, cc, objdump, [], 'host', preserve)
        report['probes']['host-' + label] = ok
        if ok:
            variants[label] = ('dispatch.c', ['-DTHREADED_TAIL'] + (['-DUSE_PRESERVE_NONE'] if preserve else []))
        if sys.platform == 'darwin':
            report['probes']['ios-' + label] = tail_probe(
                out, cc, objdump, ['-target', 'arm64-apple-ios17.0', '-isysroot',
                    output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path']).strip()], 'ios', preserve)
    if platform.machine().lower() in ('arm64', 'aarch64'):
        variants['asm'] = ('threaded.S', [])
        variants['asm-forward'] = ('threaded.S', ['-DFORWARD'])
    options = {'O2': ['-O2'], 'O3': ['-O3'], 'LTO': ['-O3', '-flto'],
               'PGO': ['-O3']}
    executables = {}
    for variant, (source, defines) in variants.items():
        for config, flags in options.items():
            label = f'{variant}-{config}'
            directory = out / label
            directory.mkdir()
            exe = directory / 'replay'
            log = []
            def build(extra):
                # Data-dependent register operands are shared across every variant.
                # Compile replay.c in C even for the optional C++ translation unit.
                flags_all = flags + extra
                commands = [
                    [cc, *flags_all, *(['-DDICTIONARY_CONTROL'] if variant == 'dictionary' else []),
                     '-std=c11', '-c', HERE / 'replay.c', '-o', directory / 'replay.o'],
                    [cxx if variant == 'cpp' else cc, *flags_all, *defines,
                     '-c', HERE / source, '-o', directory / 'dispatch.o'],
                    [cc, *flags_all, directory / 'replay.o', directory / 'dispatch.o', '-o', exe]]
                for cmd in commands:
                    log.append([str(c) for c in cmd])
                    subprocess.run(cmd, check=True)
            if config == 'PGO':
                raw = directory / 'train.profraw'
                merged = directory / 'train.profdata'
                build(['-fprofile-instr-generate'])
                subprocess.run([exe, train, str(args.rounds)], check=True, stdout=subprocess.DEVNULL,
                               env={**os.environ, 'LLVM_PROFILE_FILE': str(raw)})
                subprocess.run([profdata, 'merge', '-o', merged, raw], check=True)
                build([f'-fprofile-instr-use={merged}'])
            else:
                build([])
            report['builds'][label] = dict(commands=log, binary_bytes=exe.stat().st_size,
                                          section_sizes=output([tool('size'), exe]))
            executables[label] = exe

    expected = None
    rng = random.Random(20261029)
    for trial in range(args.repeats):
        order = list(executables)
        rng.shuffle(order)
        for label in order:
            result = json.loads(output([executables[label], held, args.rounds]))
            if expected is None:
                expected = result['digest']
            if result['digest'] != expected:
                raise RuntimeError(f'{label} register digest differs')
            result.update(variant=label, trial=trial, ns_per_step=result['nanoseconds'] / result['guest_steps'])
            report['samples'].append(result)
        (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    for label in executables:
        samples = [s['ns_per_step'] for s in report['samples'] if s['variant'] == label]
        print(f'{label:24s} {statistics.median(samples):.3f} median ns/guest instruction')


if __name__ == '__main__':
    main()
