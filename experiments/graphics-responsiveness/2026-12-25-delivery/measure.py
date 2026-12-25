#!/usr/bin/env python3
"""Recompute Duo switch latency and distinguish Wayland dispatch from pre-dispatch waits."""
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path

HERE = Path(__file__).resolve().parent
PREVIOUS = HERE.parent / '2026-12-24-scheduling'
spec = spec_from_file_location('scheduling', PREVIOUS / 'measure.py')
scheduling = module_from_spec(spec)
spec.loader.exec_module(scheduling)
raster = scheduling.raster


def report(directory, start):
    stop = start + 39
    print(directory.parent.name, directory.name)
    raster.report(directory, [(start, stop)])
    scheduling.stages(directory, start, stop)
    frames = raster.read(directory / 'frames.csv')
    taps = raster.read(directory / 'taps.csv')[start - 1:stop]
    assert len(taps) == 40
    raster.describe('switch down delivery', (t['downUs'] - 1000 * t['eventTimeMsec'] for t in taps))
    raster.describe('switch down handler', (t['downEndUs'] - t['downUs'] for t in taps))
    long = [f for f in frames if f['guestUs'] - f['commitUs'] > 100_000]
    print('Capture >100 ms, >1 s, total', len(long),
          sum(f['guestUs'] - f['commitUs'] > 1_000_000 for f in frames), len(frames))
    if 'eventInUs' not in frames[0]:
        return
    observed = [f for f in frames if f['eventInUs'] and f['commitReturnUs'] and f['flipUs']]
    for f in observed:
        assert f['commitReturnUs'] <= f['eventInUs'] <= f['guestUs']
        for key in ('preparedUs', 'eventExitUs'):
            if f[key]:
                assert f['commitReturnUs'] <= f[key] <= f['eventInUs']
        if f['presentCPUUs']:
            assert f['commitReturnCPUUs'] <= f['presentCPUUs']
    print('Ordered flip and event samples', len(observed))
    for cohort in (observed, [f for f in observed if f['guestUs'] - f['commitUs'] > 100_000]):
        print('All frames' if cohort is observed else 'Slow frames', len(cohort))
        # A flip can happen during a dispatch. Never charge time before that flip to wait.
        raster.describe('flip to batch', (max(0, f['eventInUs'] - f['flipUs']) for f in cohort))
        raster.describe('in batch after flip',
                        (f['guestUs'] - max(f['flipUs'], f['eventInUs']) for f in cohort))
        raster.describe('return to callback CPU',
                        (f['presentCPUUs'] - f['commitReturnCPUUs'] for f in cohort if f['presentCPUUs']))
        print('Prepared after flip', sum(f['preparedUs'] != '' and f['preparedUs'] > f['flipUs']
                                        for f in cohort))
    for f in sorted(observed, key=lambda row: row['guestUs'] - row['commitUs'], reverse=True)[:5]:
        print('Frame', f['frameID'], 'offsets from commit (ms)',
              {k: (f[k] - f['commitUs']) / 1000 if f[k] else None for k in
               ('commitReturnUs', 'flipUs', 'preparedUs', 'eventExitUs', 'eventInUs', 'guestUs')},
              'thread CPU since return (ms)',
              (f['presentCPUUs'] - f['commitReturnCPUUs']) / 1000 if f['presentCPUUs'] else None)


def pooled(directory):
    print('Pooled switching windows', directory.parent.name, directory.name)
    raster.report(directory, [(37, 116)])
    frames = raster.read(directory / 'frames.csv')
    all_taps = raster.read(directory / 'taps.csv')
    taps = all_taps[36:]
    raster.describe('input delivery', (t['downUs'] - 1000*t['eventTimeMsec'] for t in taps))
    raster.describe('input handler', (t['downEndUs'] - t['downUs'] for t in taps))
    long = [f for f in frames if f['guestUs'] - f['commitUs'] > 1_000_000]
    for f in long:
        print('Over 1 s', f['frameID'], f['apps'],
              'commit → callback', (f['guestUs'] - f['commitUs'])/1000,
              'CPU since return', (f['presentCPUUs'] - f['commitReturnCPUUs'])/1000
              if f.get('presentCPUUs') and f.get('commitReturnCPUUs') else None,
              'in last batch', (f['guestUs'] - f['eventInUs'])/1000 if f.get('eventInUs') else None)
    print('Entire capture ratio over 100 ms',
          sum(f['guestUs'] - f['commitUs'] > 100_000 for f in frames), '/', len(frames))
    print('First eligible unlock frame (ms)',
          (frames[all_taps[0]['firstFrame'] - 1]['guestUs']
           - all_taps[0]['downUs']) / 1000)


if __name__ == '__main__':
    trials = ((PREVIOUS / 'initial', PREVIOUS / 'repeat'),
              (HERE / 'immediate', HERE / 'immediate-repeat'),
              (HERE / 'control', HERE / 'control-repeat'),
              (HERE / 'final', HERE / 'repeat'))
    for initial, repeat in trials:
        if initial.is_dir():
            report(initial, 37)
        if repeat.is_dir():
            report(repeat, 77)
            pooled(repeat)
