#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile and qualify the native-kernel C CpuEngine adapter without images."""
from pathlib import Path
from artifacts import verify_runtime
import argparse,os,subprocess,shutil,re,json
ROOT=Path(__file__).resolve().parents[2]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--source',type=Path,default=ROOT/'.build/native-kernel/engine-work/upstream')
p.add_argument('--build',type=Path,default=ROOT/'.build/native-kernel/engine-work/interpreter-only-build')
p.add_argument('--work-dir',type=Path,default=ROOT/'.build/native-kernel/c-engine')
p.add_argument('--ubsan',action='store_true',help='Instrument current C source and harnesses')
a=p.parse_args();work=a.work_dir.resolve();work.mkdir(parents=True,exist_ok=True)
tmp=work/'tmp';tmp.mkdir(exist_ok=True);env=dict(os.environ,TMPDIR=str(tmp))
def run(cmd):
 if cmd[0]=='clang' and any(str(x).endswith('/ARM64VizNative.c') for x in cmd):cmd=[*cmd,'-mllvm','-enable-tail-merge=false']
 if a.ubsan and cmd[0] in ('clang','clang++'):cmd=[*cmd,'-O1','-g','-fsanitize=undefined','-fno-sanitize-recover=all']
 subprocess.run(list(map(str,cmd)),env=env,cwd=ROOT,check=True,timeout=180)
archive=a.build/'darwin/emulator/libuml_emulator.a'
verify_runtime(archive)
def runtime_without_adapter(name):
 copy=work/name
 shutil.copyfile(archive,copy)
 run(['ar','-d',copy,'ARM64VizNative.c.o','ARM64VizBlockCache.c.o','ARM64VizGuestMemory.c.o','ARM64VizSparseRAM.c.o','c-engine-adapter.cpp.o'])
 return copy
# Test-only controls must never leak into the app archive.
symbols=subprocess.check_output(['nm','-gU',str(archive)],text=True)
assert 'pinecone_c_engine_identity' in symbols
for name in ('make_gadget_engine','make_jit_engine','set_hot_stream_disabled','set_fixed_loop_enabled'):
 assert name not in symbols,f'unexpected production symbol {name}'
if a.ubsan:
 archive=runtime_without_adapter('instrumented-runtime.a')
 objects=[]
 native=ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative'
 flags=['-mmacosx-version-min=26.2','-I',native,'-I',native/'include','-c']
 for name in ('ARM64VizNative','ARM64VizBlockCache','ARM64VizGuestMemory','ARM64VizSparseRAM'):
  obj=work/(name+'.c.o')
  run(['clang','-std=c11',*flags,native/(name+'.c'),'-o',obj])
  objects.append(obj)
 adapter=work/'c-engine-adapter.cpp.o'
 run(['clang++','-std=c++20','-Wall','-Wextra','-Werror',*flags,'-I',a.source/'darwin','-I',a.source/'darwin/include',
      ROOT/'scripts/native-kernel/c-engine-adapter.cpp','-o',adapter])
 run(['ar','-rs',archive,adapter,*objects])
run(['clang++','-std=c++20','-O2','-I',a.source/'darwin',ROOT/'scripts/native-kernel/c-engine-capabilities.cpp','-o',work/'capabilities'])
run([work/'capabilities'])
run(['clang++','-std=c++20','-O2','-Wall','-Wextra','-Werror',ROOT/'scripts/native-kernel/c-engine-generation-policy-contracts.cpp','-o',work/'generation-policy-contracts'])
run([work/'generation-policy-contracts'])
run(['clang++','-O2','-std=c++20','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-I',a.source/'darwin','-I',a.source/'darwin/include',ROOT/'scripts/native-kernel/c-engine-contracts.cpp',f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',work/'contracts'])
# The production adapter reports aggregate LL/SC, cache and retirement data.
result=subprocess.run([str(work/'contracts')],env=env,cwd=ROOT,capture_output=True,text=True,timeout=180)
(work/'clear-profile.log').write_text(result.stdout+result.stderr)
result.check_returncode()
def profile_counters(result):
 return [dict((k,int(v)) for k,v in re.findall(r'(\w+)=(\d+)',line)) for line in result.stderr.splitlines() if line.startswith('Pinecone C clear profile:')]
primary=max(profile_counters(result),key=lambda x:x['retired'])
assert primary['LL']>0 and primary['SC']>0 and 0<primary['SC_fail']<=primary['SC']
assert primary['source_mismatch']+primary.get('source_page_events',0)>0 and primary['decodes']>0
assert primary['blocks']>0 and 'generic_dispatches' in primary and 'direct_hits' in primary
print('C clear profile contracts passed: real source retirements/decodes and LL/SC failures')
cache_main=work/'cache-main.o'
run(['clang','-O3','-std=c11','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-c',ROOT/'scripts/native-kernel/c-cache-sparse-contracts.c','-o',cache_main])
run(['clang++','-mmacosx-version-min=26.2',cache_main,f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',work/'cache-contracts'])
run([work/'cache-contracts','dense'])
run([work/'cache-contracts','sparse'])
# Public API sparse page-link collision regression also qualifies real archives.
range_main=work/'cache-range-main.o'
run(['clang','-O2','-std=c11','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-c',ROOT/'scripts/native-kernel/c-cache-range-invalidation-contracts.c','-o',range_main])
run(['clang++','-mmacosx-version-min=26.2',range_main,f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',work/'cache-range-contracts'])
run([work/'cache-range-contracts'])

run(['clang++','-O3','-std=c++20','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include',ROOT/'scripts/native-kernel/c-engine-privilege-contracts.cpp',f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',work/'privilege-contracts'])
run([work/'privilege-contracts'])

# Actual runtime fixed-loop path: exact cross-page state/fallback, not a leaf mock.
fixed_binary=work/'fixed-loop-contracts'
run(['clang++','-O2','-std=c++20','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-I',a.source/'darwin','-I',a.source/'darwin/include',ROOT/'scripts/native-kernel/c-engine-fixed-loop-contracts.cpp',f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',fixed_binary])
checked=subprocess.run([str(fixed_binary)],env=env,cwd=ROOT,capture_output=True,text=True,timeout=180)
(work/'fixed-loop.log').write_text(checked.stdout+checked.stderr)
checked.check_returncode()
rows=[json.loads(line) for line in checked.stdout.splitlines() if line.startswith('{')]
counters=profile_counters(checked)
assert len(rows)==len(counters)==393,'fixed runtime fixture and resident summary count'
for direct,factory in zip(rows[:196],rows[196:392]):
 assert all(direct[key]==factory[key] for key in ('kind','budget','retired','entries','fingerprint')), 'factory and adapter differ'
for start in (0,196):
 group=counters[start:start+196]
 assert group[13]['fixed_calls']>0 and group[13]['fixed_instructions']>0,'plain cross-page fixed path never entered'
 assert all(group[i]['fixed_instructions']>0 for i in (69,83)),'CBNZ path did not enter assembly'
 assert all(c['fixed_instructions']==0 for c in group[14:42]),'opaque/fault block admission classification changed'
 assert group[27]['hot_instruction_handlers']>0,'prepared C stream skipped the direct system-register handler'
 assert all(group[i]['fixed_instructions']>0 for i in range(97,196,14)),'mixed RAM loop never entered assembly'
assert counters[-1]['fixed_instructions']>200,'warm RAM miss did not reach assembly'
print('PASS fixed runtime 393 cases: budgets, publication, retained fallback and precise warm RAM fault')

# Reuse the real-MMU fixture for gate lifetime and executable-alias publication.
for name in ('quiescence','alias-publication','mapping-retention','cross-generation-publication','code-stamp-races','code-stamp-contracts','generation-contracts','lazy-publication','hot-memory-contracts','backedge-contracts','sha2-contracts','trusted-guard-contracts','atomic-runtime-contracts','source-page-retirement-contracts'):
 run(['clang++','-O2','-std=c++20','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-I',a.source/'darwin','-I',a.source/'darwin/include',ROOT/'scripts/native-kernel'/('c-engine-'+name+'.cpp'),f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',work/(name+'-contracts')])
 run([work/(name+'-contracts')])
 if name=='generation-contracts':
  checked=subprocess.run([str(work/(name+'-contracts'))],env=env,cwd=ROOT,capture_output=True,text=True,check=True,timeout=180)
  (work/'generation-profile.log').write_text(checked.stdout+checked.stderr)
  counters=profile_counters(checked)
  primary=max(counters,key=lambda row:row['retired'])
  assert primary['capacity_evictions']>0 and primary['generation_replacements']>0
  assert primary['generation_recycle']==primary['capacity_evictions']+primary['generation_replacements']
  assert primary['begin_failures']>=primary['generation_replacements'] and primary['last_begin_errno']>0
  assert primary['shadow_lifetime_resets']==primary['generation_replacements']
  assert primary['shadow_events']>0 and primary['shadow16']>=primary['shadow24']>=primary['shadow32']>=primary['shadow64']


# Exercise the same native bindings included in the app.
for name in ('native-atomic-callback','native-cache-preserving-callback','native-fp-environment','hot-memory','c-native-guard'):
 source=ROOT/'scripts'/(name+'-harness.c')
 if name in ('hot-memory','c-native-guard'):
  source=ROOT/'scripts/native-kernel'/('c-hot-memory-harness.c' if name=='hot-memory' else 'c-native-guard-harness.c')
 obj=work/(name+'.o')
 run(['clang','-O3','-std=c11','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-c',source,'-o',obj])
 run(['clang++','-mmacosx-version-min=26.2',obj,f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',work/name])
 run([work/name])

# Isolate differential controls in test objects. The app archive has no setters.
controls=['-DAVZ_NATIVE_TEST_CONTROLS=1','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include']
test_objects=[]
for name in ('ARM64VizNative','ARM64VizBlockCache','ARM64VizGuestMemory','ARM64VizSparseRAM'):
 obj=work/(name+'-test.o')
 run(['clang','-O3','-std=c11',*controls,'-c',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative'/(name+'.c'),'-o',obj])
 test_objects.append(obj)
for name in ('compact-core-harness','compact-edge-guards-harness','compact-fullblock-harness',
             'compact-hot-memory-harness','hot-stream-contracts','hot-inplace-contracts'):
 run(['clang','-O3','-std=c11',*controls,ROOT/'scripts/native-kernel'/(name+'.c'),*test_objects,'-o',work/name])
 run([work/name])

# Native-only opaque prepared-stream ownership: failed install retains caller
# ownership, invalidation/clear/eviction destroy exactly once.
owned_main=work/'cache-owned-stream.o'
run(['clang','-O2','-std=c11','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-c',ROOT/'scripts/native-kernel/c-cache-owned-stream-contracts.c','-o',owned_main])
run(['clang++','-mmacosx-version-min=26.2',owned_main,f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',work/'cache-owned-stream'])
run([work/'cache-owned-stream'])

# Real ARM hardware differential for the indexed SIMD family, including
# all element lanes, aliases and exact budget prefixes.
indexed_mulh=work/'indexed-mulh.o'
run(['clang','-O2','-std=c11','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-c',ROOT/'scripts/native-kernel/native-indexed-mulh-contracts.c','-o',indexed_mulh])
run(['clang++','-mmacosx-version-min=26.2',indexed_mulh,f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',work/'indexed-mulh-contracts'])
run([work/'indexed-mulh-contracts'])

# Native provider ordering/lifetime proof, including a strict C token reader.
reader=work/'guard-view-reader.o'
run(['clang','-O2','-std=c11','-Wall','-Wextra','-Werror','-I',a.source/'darwin/include','-c',ROOT/'scripts/native-kernel/native-guard-views-reader.c','-o',reader])
run(['clang++','-O2','-std=c++20','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2','-I',a.source/'darwin','-I',a.source/'darwin/include',ROOT/'scripts/native-kernel/native-guard-views-contracts.cpp',reader,f'-Wl,-force_load,{archive}','-framework','Foundation','-lcompression','-o',work/'guard-view-contracts'])
run([work/'guard-view-contracts'])

# Private production NZCV primitive versus an independent portable oracle.
# This harness includes Native.c; only its supporting objects are linked.
flag_objects=[]
for name in ('ARM64VizBlockCache','ARM64VizGuestMemory','ARM64VizSparseRAM'):
 obj=work/(name+'-flags.o');flag_objects.append(obj)
 run(['clang','-O3','-std=c11','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-c',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative'/(name+'.c'),'-o',obj])
run(['clang','-O3','-std=c11','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include',ROOT/'scripts/native-kernel/native-flags-harness.c',*flag_objects,'-o',work/'flags-contracts'])
run([work/'flags-contracts'])

# Storage lifetime/failure tests include Cache.c to reach allocator hooks.
# Extract supporting C objects from an integrated archive instead of linking
# its Cache.o again. The actual runtime is independently tested above.
storage_support=[]
for name in ('ARM64VizNative','ARM64VizGuestMemory','ARM64VizSparseRAM'):
 obj=work/(name+'-storage.o')
 with obj.open('wb') as stream:
  subprocess.run(['ar','-p',str(archive),name+'.c.o'],stdout=stream,env=env,cwd=ROOT,check=True,timeout=30)
 storage_support.append(obj)
obj=work/'storage-main.o'
run(['clang','-O3','-std=c11','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-c',ROOT/'scripts/native-kernel/c-cache-storage-contracts.c','-o',obj])
run(['clang++','-mmacosx-version-min=26.2',obj,*storage_support,'-framework','Foundation','-lcompression','-o',work/'storage-contracts'])
run([work/'storage-contracts'])

# Test the actual C++ error boundary with source-level allocator interception.
fault_runtime=runtime_without_adapter('fault-runtime.a')
obj=work/'storage-fault-hook.o'
run(['clang','-O3','-std=c11','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-c',ROOT/'scripts/native-kernel/c-cache-storage-fault-hook.c','-o',obj])
run(['clang++','-O2','-std=c++20','-Wall','-Wextra','-Werror','-mmacosx-version-min=26.2','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative','-I',ROOT/'Dependencies/Pinecone64/Sources/ARM64VizNative/include','-I',a.source/'darwin','-I',a.source/'darwin/include',ROOT/'scripts/native-kernel/c-engine-adapter.cpp',ROOT/'scripts/native-kernel/c-engine-storage-failure.cpp',obj,*storage_support,f'-Wl,-force_load,{fault_runtime}','-framework','Foundation','-lcompression','-o',work/'storage-failure-contracts'])
run([work/'storage-failure-contracts'])
