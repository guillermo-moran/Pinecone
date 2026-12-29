#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Record the verified Pinecone Alpine C runtime and its source provenance."""
import argparse
import json
from pathlib import Path
from artifacts import CAPABILITY_PROFILE, digest, verify_runtime, cpu_source_hashes

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('runtime', type=Path)
parser.add_argument('--output', type=Path)
args = parser.parse_args()
runtime = args.runtime.resolve(strict=True)
capacity = verify_runtime(runtime)
receipt = {
    'schemaVersion': 1,
    'cpuEngine': 'c',
    'runtimeSHA256': digest(runtime),
    'sourceSHA256': cpu_source_hashes(),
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
