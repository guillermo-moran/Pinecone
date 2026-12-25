#!/usr/bin/env python3
"""Recompute Duo timings from guest presentation and input traces."""
import csv
from math import ceil
from pathlib import Path
from statistics import median

HERE = Path(__file__).resolve().parent


def read(path):
    with path.open() as source:
        return [{k: int(v) if v.isdigit() else v for k, v in row.items()}
                for row in csv.DictReader(source)]


def describe(label, values):
    times = sorted(v / 1000 for v in values)
    if times:
        print(f"  {label:28s} {median(times):8.2f} {times[ceil(len(times)*.9)-1]:8.2f} ms")


def report(directory, cohorts):
    taps = read(directory / 'taps.csv')
    frames = read(directory / 'frames.csv')
    assert [f['frameID'] for f in frames] == list(range(1, len(frames) + 1))
    print(f"{directory.name}   {len(frames)} presentations, {len(taps)} taps     p50      p90")
    slow = max(frames, key=lambda f: f['guestUs'] - f['commitUs'])
    print(f"  longest commit to callback {slow['frameID']}: {(slow['guestUs']-slow['commitUs'])/1000:.2f} ms")
    groups = {}
    for index, tap in enumerate(taps):
        cap = taps[index+1]['downUs'] if index+1 < len(taps) else frames[-1]['guestUs']+1
        assert tap['tap'] == index+1 and tap['downEndUs'] <= tap['upUs'] <= tap['upEndUs'] < cap
        group = [f for f in frames if tap['downEndUs'] <= f['renderUs'] and f['guestUs'] < cap]
        groups[index+1] = group
        assert tap['firstFrame'] == (group[0]['frameID'] if group else '')
        if tap['workload'].endswith(('_return', '_first')):
            target = 'org.gnome.' + ('Calculator' if tap['workload'].startswith('calculator') else 'TextEditor')
            match = next((f['frameID'] for f in group if target in f['apps'].split('|')), '')
            assert match == tap['firstFocusedFrame']
    for name in ('editor_first', 'calculator_first', 'editor_spaced', 'calculator_digit'):
        key = 'firstFocusedFrame' if name.endswith('_first') else 'firstFrame'
        describe(name, (frames[t[key]-1]['guestUs'] - t['downUs'] for t in taps
                        if t['workload'] == name and t[key]))

    for start, stop in cohorts:
        windows, intervals, returns = [], [], []
        missed = []
        switches = taps[start-1:stop]
        for tap in switches:
            group = groups[tap['tap']]
            window = [f for f in group if f['guestUs'] < tap['downUs'] + 1_000_000]
            windows.extend(window)
            intervals.extend(b['guestUs']-a['guestUs'] for a, b in zip(window, window[1:]))
            if not tap['workload'].endswith('_return'):
                continue
            focus = tap['firstFocusedFrame']
            if not focus:
                missed.append(tap['tap'])
                continue
            path = [f for f in group if f['frameID'] <= focus]
            total = path[-1]['guestUs'] - tap['downUs']
            render = sum(f['submitUs'] - f['renderUs'] for f in path)
            post = sum(f['guestUs'] - f['submitUs'] for f in path)
            returns.append((len(path)-1, total, render, post, total-render-post,
                            path[0]['renderUs']-tap['downUs']))
        print(f"Taps {start}–{stop}, {len(windows)} frames, {len(intervals)} intervals, "
              f"{1e6*len(intervals)/sum(intervals):.3f} FPS")
        describe("tap spacing", (b['downUs']-a['downUs'] for a,b in zip(switches, switches[1:])))
        lag, tap_id = max((t['downUs']-1000*t['eventTimeMsec'], t['tap']) for t in switches)
        print(f"  max dispatch lag {lag/1000:.2f} ms at tap {tap_id}")
        describe("presentation interval", intervals)
        describe("render to callback", (f['guestUs']-f['renderUs'] for f in windows))
        print("  intervals within 33⅓ ms", sum(30*d <= 1e6 for d in intervals))
        for name, end, begin in [('render', 'submitUs', 'renderUs'),
                                 ('render thread CPU', 'submitCPUUs', 'renderCPUUs'),
                                 ('submit to commit', 'commitUs', 'submitUs'),
                                 ('commit to callback', 'guestUs', 'commitUs')]:
            describe(name, (f[end]-f[begin] for f in windows))
        print("  renders over 33⅓ ms", sum(30*(f['submitUs']-f['renderUs']) > 1e6 for f in windows))
        print("  focus hits", len(returns), "misses", missed,
              "median intermediate frames", median(r[0] for r in returns))
        for i, label in enumerate(['to focus', 'render through focus', 'submit through callback',
                                   'before and between frames', 'first render start'], 1):
            describe(label, (r[i] for r in returns))


if __name__ == '__main__':
    report(HERE.parent / '2026-12-24-duo', [(67, 106)])
    report(HERE, [(37, 76), (77, 116), (37, 116)])
    report(HERE / 'final', [(37, 76)])
