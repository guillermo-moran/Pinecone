#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare the established C API and Kernarium in identical native-MMU probes.

Supply an independently built reference archive for this differential fixture.
Pinecone's build scripts always produce the Alpine C engine.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import statistics
import subprocess

ROOT=Path(__file__).resolve().parents[2]
WORK=ROOT/'.build/native-kernel/c-compare'

def digest(path):
    value=hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda:stream.read(1024*1024),b''): value.update(chunk)
    return value.hexdigest()

def run(command,env,log):
    with log.open('w') as stream:
        subprocess.run(list(map(str,command)),env=env,cwd=ROOT,stdout=stream,
                       stderr=subprocess.STDOUT,check=True,timeout=180)

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source',type=Path,default=ROOT/'.build/native-kernel/engine-work/upstream')
    parser.add_argument('--build',type=Path,required=True,help='independently built reference archive directory')
    parser.add_argument('--samples',type=int,default=5)
    parser.add_argument('--loops',type=int,default=1048576)
    args=parser.parse_args()
    source=args.source.resolve(strict=True)
    archive=args.build.resolve(strict=True)/'darwin/emulator/libuml_emulator.a'
    if not archive.is_file(): parser.error('build the Kernarium interpreter-only console archive first')
    if b'pinecone_c_engine_identity' in archive.read_bytes():
        parser.error('comparison requires an independent Kernarium reference archive')
    WORK.mkdir(parents=True,exist_ok=True)
    temporary=WORK/'tmp';temporary.mkdir(exist_ok=True)
    env=dict(os.environ,TMPDIR=str(temporary))
    fixture=ROOT/'scripts/native-kernel/compare-c-kernarium.cpp'
    sources=[ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative'/name for name in ('ARM64VizNative.c','ARM64VizBlockCache.c','ARM64VizGuestMemory.c','ARM64VizSparseRAM.c')]
    adapter=ROOT/'scripts/native-kernel/c-engine-adapter.cpp'
    patches=[ROOT/'scripts/native-kernel'/name for name in
             ('native-c-engine.patch','native-guard-views.patch','native-execution-revocation.patch')]
    recorded=[fixture,adapter,*patches,*sources,*sorted((ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative').rglob('*.h')),*sorted((ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative').rglob('*.inc')),*sorted((ROOT/'scripts/native-kernel').glob('*.hpp'))]
    hashes={str(p.relative_to(ROOT)):digest(p) for p in recorded}
    objects=[]
    for index,path in enumerate(sources):
        target=WORK/f'core-{index}.o';objects.append(target)
        run(['clang','-O3','-std=c11','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include',
             *(['-mllvm','-enable-tail-merge=false'] if path.name=='ARM64VizNative.c' else []),'-c',path,'-o',target],env,WORK/f'compile-{index}.log')
    binary=WORK/'compare'
    run(['clang++','-O2','-std=c++20','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2',
         '-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',source/'darwin','-I',source/'darwin/include',
         fixture,adapter,*objects,f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',binary],
        env,WORK/'link.log')
    rows=[]
    for engine in ('c-baseline','c-prepared','c-integrated','kernarium'):
        output=WORK/f'{engine}.jsonl'
        with output.open('w') as stdout,(WORK/f'{engine}.stderr').open('w') as stderr:
            subprocess.run([str(binary),engine,str(args.samples),str(args.loops)],env=env,cwd=ROOT,
                           stdout=stdout,stderr=stderr,check=True,timeout=120)
        rows.extend(json.loads(line) for line in output.read_text().splitlines())
    for path in recorded:
        if digest(path)!=hashes[str(path.relative_to(ROOT))]:
            raise RuntimeError(f'{path} changed while compiling or measuring; rerun against stable sources')
    summary=[]
    for name in ('alu','memory','mixed'):
        selected=[r for r in rows if r['workload']==name]
        if len({(r['knownInstructions'],r['fingerprint']) for r in selected})!=1:
            raise RuntimeError(f'{name}: architectural state or memory differs')
        rates={engine:statistics.median(r['knownMIPS'] for r in selected if r['engine']==engine and r['sample']>0)
               for engine in ('c-baseline','c-prepared','c-integrated','kernarium')}
        summary.append(dict(workload=name,baselineKnownMIPS=rates['c-baseline'],preparedKnownMIPS=rates['c-prepared'],integratedKnownMIPS=rates['c-integrated'],kernariumKnownMIPS=rates['kernarium'],
                            preparedSpeedRatio=rates['c-prepared']/rates['c-baseline'],referenceSpeedRatio=rates['kernarium']/rates['c-prepared']))
    receipt=dict(summary=summary,sourceSHA256=hashes,referenceArchiveSHA256=digest(archive),
                 binarySHA256=digest(binary),loops=args.loops,warmSamples=args.samples,
                 referenceRevision=subprocess.check_output(['git','-C',str(source),'rev-parse','HEAD'],text=True).strip(),
                 referenceSourceDiffSHA256=hashlib.sha256(subprocess.check_output(['git','-C',str(source),'diff'])).hexdigest(),
                 compiler=subprocess.check_output(['clang','--version'],text=True).splitlines()[0],
                 rawRows=rows,limitations=[
                     'Synthetic native-MMU callbacks only. Guest boot times are unmeasured.',
                     'No TBI/sysregister/atomic/exclusive/signal integration claim.',
                     'Reference may overcount long-loop reported retirement; denominator is verified known guest work.'])
    output=WORK/'results.json';output.write_text(json.dumps(receipt,indent=2)+'\n')
    for row in summary:
        print(f"{row['workload']:6s}: C baseline {row['baselineKnownMIPS']:.2f}, prepared {row['preparedKnownMIPS']:.2f}, integrated {row['integratedKnownMIPS']:.2f}, Kernarium {row['kernariumKnownMIPS']:.2f} known-work MIPS; prepared/baseline {row['preparedSpeedRatio']:.3f}x; reference/prepared {row['referenceSpeedRatio']:.2f}x")
    print(output)

if __name__=='__main__': main()
