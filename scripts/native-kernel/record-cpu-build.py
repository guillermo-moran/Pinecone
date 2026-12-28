#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Record the verified Pinecone Alpine C runtime and its source provenance."""
import argparse
import json
from pathlib import Path
from artifacts import CAPABILITY_PROFILE, digest, verify_runtime

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('runtime', type=Path)
parser.add_argument('--output', type=Path)
args = parser.parse_args()
runtime = args.runtime.resolve(strict=True)
capacity = verify_runtime(runtime)
native_sources = ROOT / 'Dependencies/Pinecone64/Sources/ARM64VizNative'
tooling = ROOT / 'scripts/native-kernel'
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
receipt = {
    'schemaVersion': 1,
    'cpuEngine': 'c',
    'runtimeSHA256': digest(runtime),
    'sourceSHA256': {str(s.relative_to(ROOT)): digest(s) for s in sources},
    'capabilityProfile': CAPABILITY_PROFILE,
    'nativeGenerationPolicy': {
        'id': 'native-generation-policy-v1',
        'capacity': capacity,
        'selectedOwnerFastPath': True,
        'shadowCapacity': 128,
        'headerSHA256': digest(ROOT / 'scripts/native-kernel/c-engine-generation-policy.hpp'),
    },
}
output = args.output or runtime.with_name(runtime.name + '.cpu.json')
output.write_text(json.dumps(receipt, indent=2) + '\n')
print(output)
