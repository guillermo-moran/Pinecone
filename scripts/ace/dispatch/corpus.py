"""Sample register pairs using weights from archived guest hot-PC windows."""
from collections import Counter
import argparse
import random
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from profile_input import snapshot_rows


def kind(word):
    rd, rn, rm = word & 31, (word >> 5) & 31, (word >> 16) & 31
    if rd == 31:
        return None
    if word & 0x7fe0ffe0 == 0x2a0003e0 and rm != 31:
        return 'mov'
    if rn == 31:
        return None
    if word & 0x7f800000 == 0x11000000:
        return 'addi'
    if rm != 31 and word & 0x7fe0fc00 == 0x0b000000:
        return 'add'
    return None


def sample(files, seed, size):
    pairs = Counter()
    for words, weight in snapshot_rows(files).items():
        for a, b in zip(words, words[1:]):
            shape = kind(int(a, 16)), kind(int(b, 16))
            if shape in {('addi', 'addi'), ('add', 'add'), ('addi', 'add'), ('mov', 'mov')}:
                pairs[(a, b)] += weight
    if not pairs:
        raise ValueError('capture contains no eligible register pairs')
    keys = sorted(pairs)
    return random.Random(seed).choices(keys, weights=[pairs[k] for k in keys], k=size)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('captures', type=Path, nargs='+')
    parser.add_argument('--seed', type=int, default=20261029)
    parser.add_argument('--size', type=int, default=16384)
    args = parser.parse_args()
    if not 1 <= args.size <= 65536:
        parser.error('--size must be in 1...65536')
    for pair in sample(args.captures, args.seed, args.size):
        print(*pair)
