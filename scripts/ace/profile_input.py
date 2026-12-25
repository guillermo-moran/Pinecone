"""Convert archived hot-PC JSON snapshots to weighted raw-word input for ace-rank.

Repeated snapshots in a run contain cumulative counters. Keep the maximum for
each (vCPU, PC, instruction words). Pass snapshots from one run at a time.
"""
import argparse
from collections import Counter
import json
from pathlib import Path


def snapshot_rows(files):
    peaks = Counter()
    for path in files:
        sample = json.loads(path.read_text())
        for key in ('hotPCs', 'secondaryHotPCs'):
            for row in sample.get(key, ()):
                raw = row.get('instructions', '')
                items = raw.split() if isinstance(raw, str) else raw
                digits = [w.removeprefix('0x') for w in items]
                if any(not w or any(c not in '0123456789abcdefABCDEF' for c in w)
                       or len(w.lstrip('0')) > 8 for w in digits):
                    raise ValueError(f'Invalid raw instruction in {path}: {items}')
                words = tuple(f'{int(w, 16):08x}' for w in digits)
                if not words:
                    continue
                count = int(row['samples'])
                if count < 0:
                    raise ValueError(f'Negative sample count in {path}')
                location = (row.get('vcpu', key), row['pc'], words)
                peaks[location] = max(peaks[location], count)
    words_only = Counter()
    for (_, _, words), count in peaks.items():
        words_only[words] += count
    return words_only


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('snapshots', nargs='+', type=Path)
    for words, count in sorted(snapshot_rows(parser.parse_args().snapshots).items()):
        if count:
            print(f'{count}*', *words)
