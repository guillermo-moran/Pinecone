#!/usr/bin/env python3
"""Validate a fresh Duo UART capture and write only benchmark fields to CSV."""
import argparse
import csv
import json
from collections import Counter
from pathlib import Path

COLUMNS = (
    'frameID renderUs submitUs commitUs readyUs dispatchUs commitReturnUs flipUs guestUs '
    'renderCPUUs submitCPUUs commitCPUUs eventInUs preparedUs eventExitUs commitReturnCPUUs '
    'presentCPUUs inputSequence apps'
).split()

LAUNCH = ['unlock', 'editor_first'] + ['editor_spaced'] * 10 + ['backspace'] * 10
LAUNCH += ['home', 'calculator_first'] + ['calculator_digit'] * 10 + ['calculator_clear', 'home']
SWITCH = ['editor_return', 'home_from_editor', 'calculator_return', 'home_from_calculator']


def export(log, destination):
    rows, requests = [], []
    for line in log.read_text(errors='replace').splitlines():
        if 'PINECONE_TRACE {' in line:
            rows.append(json.loads(line.split('PINECONE_TRACE ', 1)[1]))
        if 'PINECONE_APP_LIFECYCLE ' in line and '"requested"' in line:
            requests.append(json.loads(line.split('PINECONE_APP_LIFECYCLE ', 1)[1])['desktopID'])

    frames = [r for r in rows if r['event'] == 'present']
    touches = [r for r in rows if r['event'] == 'touch']
    assert len({r['epoch'] for r in rows}) == len({r['outputID'] for r in frames}) == 1
    assert len(rows) == len(frames) + len(touches)
    assert all(f['frameID'] == i for i, f in enumerate(frames, 1))
    assert all(f['renderUs'] <= f['submitUs'] <= f['commitUs'] <= f['guestUs'] for f in frames)
    assert all(t['inputSequence'] == i + 1 and t['phase'] == ('up' if i % 2 else 'down')
               for i, t in enumerate(touches))
    down, up = touches[::2], touches[1::2]
    print(len(frames), 'frames,', len(down), 'taps, requests', Counter(requests))
    assert len(down) == len(up) and len(down) in (76, 116)
    labels = LAUNCH + SWITCH * ((len(down) - len(LAUNCH)) // 4)
    taps = []
    for i, (label, touch, release) in enumerate(zip(labels, down, up, strict=True)):
        cap = down[i + 1]['guestUs'] if i + 1 < len(down) else frames[-1]['guestUs'] + 1
        assert touch['guestUs'] <= touch['handlerEndUs'] <= release['guestUs'] <= release['handlerEndUs'] < cap
        eligible = [f for f in frames if touch['handlerEndUs'] <= f['renderUs'] and f['guestUs'] < cap]
        target = ''
        if label.endswith(('_first', '_return')):
            name = 'org.gnome.' + ('TextEditor' if label.startswith('editor') else 'Calculator')
            target = next((f['frameID'] for f in eligible if name in f['apps']), '')
            if not target:
                print('Missed focus before next tap', i + 1, label)
        taps.append([i + 1, label, touch['inputSequence'], touch['eventTimeMsec'], touch['guestUs'],
                     touch['handlerEndUs'], release['guestUs'], release['handlerEndUs'],
                     eligible[0]['frameID'] if eligible else '', target])
    destination.mkdir(parents=True)
    with (destination / 'frames.csv').open('w') as stream:
        writer = csv.writer(stream, lineterminator='\n')
        writer.writerow(COLUMNS)
        for frame in frames:
            writer.writerow([frame.get(k, '') for k in COLUMNS[:-1]] + ['|'.join(frame['apps'])])
    with (destination / 'taps.csv').open('w') as stream:
        writer = csv.writer(stream, lineterminator='\n')
        writer.writerow(['tap', 'workload', 'downSequence', 'eventTimeMsec', 'downUs', 'downEndUs',
                         'upUs', 'upEndUs', 'firstFrame', 'firstFocusedFrame'])
        writer.writerows(taps)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    export(args.log, args.destination)
