#!/usr/bin/env python3
"""Repeat the Duo raster benchmark and split guest wait times by stage."""
import importlib.util
from collections import defaultdict
from pathlib import Path
from statistics import median

HERE = Path(__file__).resolve().parent
PREVIOUS = HERE.parent / '2026-12-24-raster'
spec = importlib.util.spec_from_file_location('raster', PREVIOUS / 'measure.py')
raster = importlib.util.module_from_spec(spec)
spec.loader.exec_module(raster)


def stages(directory, start=37, end_tap=76):
    taps = raster.read(directory / 'taps.csv')
    frames = raster.read(directory / 'frames.csv')
    for f in frames:
        if f['commitReturnUs']:
            assert (f['readyUs'] <= f['dispatchUs'] <= f['renderUs'] <=
                    f['submitUs'] <= f['commitUs'] <= f['commitReturnUs'] <= f['guestUs'])
        if f['flipUs']:
            assert f['commitUs'] <= f['flipUs'] <= f['guestUs']
    active = []
    for i in range(start - 1, end_tap):
        t = taps[i]
        end = min(t['downUs'] + 1_000_000,
                  taps[i+1]['downUs'] if i+1 < len(taps) else frames[-1]['guestUs'] + 1)
        active.extend(f for f in frames if t['downEndUs'] <= f['renderUs'] and f['guestUs'] < end)
    print('Guest event timing in the same switch windows')
    for start, end in [('readyUs', 'dispatchUs'), ('dispatchUs', 'renderUs'),
                       ('commitUs', 'commitReturnUs'), ('commitReturnUs', 'guestUs'),
                       ('commitUs', 'flipUs'), ('flipUs', 'guestUs')]:
        values = [f[end] - f[start] for f in active if f[start] and f[end]]
        raster.describe(f'{start}–{end} ({len(values)})', values)
    print('All frames with commit-to-callback > 100 ms',
          sum(f['guestUs'] - f['commitUs'] > 100_000 for f in frames))
    for f in sorted(frames, key=lambda r: r['guestUs'] - r['commitUs'], reverse=True)[:5]:
        print(f["frameID"], {k: (f[k]-f['commitUs'])/1000 if f[k] else None
                             for k in ['commitReturnUs', 'flipUs', 'guestUs']})


def dispatch():
    groups = defaultdict(list)
    for row in raster.read(HERE / 'dispatch.csv'):
        groups[row['ringBlocks'], row['engine']].append(float(row['nsPerBlock']))
    print('Ring length, median ns/block before and after')
    for n in sorted({n for n, _ in groups}):
        assert len(groups[n, 'baseline']) == len(groups[n, 'candidate']) == 360
        print(n, *(round(median(groups[n, v]), 3) for v in ('baseline', 'candidate')))


if __name__ == '__main__':
    dispatch()
    for directory, start in [(PREVIOUS / 'final', 37), (HERE / 'initial', 37),
                             (HERE / 'repeat', 77), (HERE / 'priority', 37), (HERE / 'control', 37)]:
        print(directory.parent.name, directory.name)
        raster.report(directory, [(start, start + 39)])
        if directory.parent == HERE and directory.name != 'control':
            stages(directory, start, start + 39)
