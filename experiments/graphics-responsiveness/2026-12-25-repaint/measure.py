#!/usr/bin/env python3
"""Compare warm app switching on the closed Duo. See repaint.md for the protocol."""
import csv
import json
import sys
from math import ceil
from pathlib import Path
from statistics import median

HERE = Path(__file__).resolve().parent
COLUMNS = ('inputSequence', 'frameID', 'guestUs', 'handlerEndUs', 'renderUs',
           'submitUs', 'renderCPUUs', 'submitCPUUs', 'apps')


def extract(source, dest):
    # Retain only timing data and app identities from a dedicated replay.
    with source.open(errors='replace') as stream, dest.open('w', newline='') as out:
        writer = csv.DictWriter(out, fieldnames=COLUMNS, lineterminator='\n')
        writer.writeheader()
        epochs = set()
        for line in stream:
            _, _, data = line.partition('PINECONE_TRACE ')
            if not data:
                continue
            event = json.loads(data)
            if event['event'] == 'touch' and event['phase'] != 'down':
                continue
            if event['event'] not in ('touch', 'present'):
                continue
            epochs.add(event['epoch'])
            event['apps'] = '|'.join(event.get('apps', []))
            writer.writerow({k: event.get(k, '') for k in COLUMNS})
        assert len(epochs) == 1


def report(path):
    with path.open() as stream:
        rows = [{k: int(v) if v and k != 'apps' else v for k, v in row.items()}
                for row in csv.DictReader(stream)]
    frames = [r for r in rows if r['frameID']]
    taps = [r for r in rows if r['handlerEndUs']]
    assert [f['frameID'] for f in frames] == list(range(1, len(frames)+1))
    assert [t['inputSequence'] for t in taps] == list(range(1, 50, 2))
    windows, intervals, latency, focus = [], [], [], []
    gaps, drawing, post = [], [], []
    by_action = {'Calculator': [], 'Home': [], 'Second shortcut': []}
    for i, tap in enumerate(taps[5:]):
        down = tap['guestUs']
        end = taps[i+6]['guestUs'] if i+6 < len(taps) else down + 2_700_000
        group = [f for f in frames if f['renderUs'] >= tap['handlerEndUs'] and f['guestUs'] < end]
        window = [f for f in group if f['guestUs'] < down + 1_000_000]
        windows.extend(window)
        action = 'Home' if i % 2 else 'Calculator' if i % 4 == 0 else 'Second shortcut'
        for a, b in zip(window, window[1:]):
            interval = b['guestUs'] - a['guestUs']
            intervals.append(interval)
            by_action[action].append(interval)
            if 30 * interval > 1_000_000:
                gaps.append(b['renderUs'] - a['guestUs'])
                drawing.append(b['submitUs'] - b['renderUs'])
                post.append(b['guestUs'] - b['submitUs'])
        if group:
            latency.append(group[0]['guestUs']-down)
        if i % 4 == 0:
            target = 'org.gnome.Calculator'
            match = next((f for f in group if target in f['apps'].split('|')), None)
            if match:
                focus.append(match['guestUs']-down)

    def show(label, values):
        times = sorted(values)
        if times:
            print(f'{label:<20} {len(times):4} {median(times)/1000:7.2f} {times[ceil(.9*len(times))-1]/1000:7.2f}')

    print(f'{path.name}  {len(frames)} total presentations, {len(windows)} in warm windows')
    print(f'{1e6*len(intervals)/sum(intervals):.2f} FPS, {sum(x*30 <= 1e6 for x in intervals)}/{len(intervals)} within budget')
    for action, times in by_action.items():
        if times:
            print(f'{action:<20} {len(times):4} intervals, {1e6*len(times)/sum(times):.2f} FPS')
    print('                        N  median     p90 (ms)')
    show('Frame interval', intervals)
    show('Tap to next frame', latency)
    show('Calculator focus', focus)
    show('Render CPU', (f['submitCPUUs']-f['renderCPUUs'] for f in windows))
    show('Render elapsed', (f['submitUs']-f['renderUs'] for f in windows))
    show('Submit to callback', (f['guestUs']-f['submitUs'] for f in windows))
    show('Late frame wait', gaps)
    show('Late frame render', drawing)
    show('Late frame post', post)
    return intervals


if __name__ == '__main__':
    if len(sys.argv) == 3:
        extract(Path(sys.argv[1]), Path(sys.argv[2]))
        report(Path(sys.argv[2]))
    else:
        clean = []
        for file in sorted(HERE.glob('*.csv')):
            intervals = report(file)
            if file.name in ('scaled.csv', 'scaled-repeat.csv'):
                clean.extend(intervals)
        if clean:
            print(f'Final runs pooled  {1e6*len(clean)/sum(clean):.2f} FPS, '
                  f'{sum(x*30 <= 1e6 for x in clean)}/{len(clean)} within budget')
