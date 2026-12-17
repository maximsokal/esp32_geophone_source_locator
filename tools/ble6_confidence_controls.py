"""Host-only confidence controls on identical saved IQ and stationary windows."""
import csv
import itertools
import json
import os
from collections import defaultdict

import ble6_series_benchmark as series
from ble6_window_diagnostics import check, replay

OUT = series.ROOT / '.test-build/ble-controls'
SOURCE = series.BUILD
ARMS = ('stock', 'no_disagreement', 'no_grid')


def prepare():
    info = json.loads((SOURCE/'report.json').read_text())
    cases = list(replay.ocm_cases()) + list(replay.wieme_cases())
    for name in ('owl-indoor.parquet', 'owl-outdoor.parquet'):
        cases.extend(itertools.islice(replay.owl_cases(replay.OWL/name, stride=1, include_failures=True),
                                      info['owl_limit']))
    if len(cases) != info['inputs']:
        raise ValueError('Source count changed')
    OUT.mkdir(parents=True, exist_ok=True)
    work = OUT/'iq'
    old = os.environ.get('BLE6_REPLAY_CONTROLS')
    os.environ['BLE6_REPLAY_CONTROLS'] = str(OUT/'scores.csv')
    try:
        raw, _ = replay.build_and_replay([c for c in cases if not c.get('failed')], workdir=work)
    finally:
        if old is None:
            del os.environ['BLE6_REPLAY_CONTROLS']
        else:
            os.environ['BLE6_REPLAY_CONTROLS'] = old
    for file in ('input.bin', 'output.bin', 'firmware.bin'):
        if replay.sha256(work/('legacy.bin' if file == 'firmware.bin' else file)) != replay.sha256(SOURCE/'iq-replay'/file):
            raise ValueError('Changed replay '+file)
    rows = series.firmware_rows(cases, raw, replay.firmware_results(work, historical=True))
    with (OUT/'scores.csv').open() as stream:
        values = csv.reader(stream)
        for c, row in zip(cases, rows, strict=True):
            scores = [0, 0] if c.get('failed') else list(map(int, next(values)))
            if len(scores) != 2 or any(v < row['confidence'] or v > 1000 for v in scores):
                raise ValueError('Invalid scores')
            row['scores'] = [row['confidence'], *scores]
        if next(values, None) is not None:
            raise ValueError('Score count mismatch')
    windows, dropped = series.windows(rows)
    if dropped != info['rows_not_in_complete_windows'] or len(windows) != info['windows']:
        raise ValueError('Window inventory changed')
    return windows


def metrics(rows):
    errors = [abs(e) for e in rows if e is not None]
    hits = sum(e <= 400 for e in errors)
    return dict(windows=len(rows), accepted=len(errors), coverage=len(errors)/len(rows),
                p95_mm=replay.percentile(errors, .95), gross_gt2m=sum(e > 2000 for e in errors),
                hits_40cm=hits, hit_rate=hits/len(rows))


def compare(windows):
    saved = json.loads((SOURCE/'windows.json').read_text())
    report = {}
    for arm, name in enumerate(ARMS):
        samples = [[(r['mm'], r['scores'][arm]) for r in w] for w in windows]
        for extended in (False, True):
            label = name + ('_full' if extended else '_retry2')
            results = series.native_windows(samples, OUT/label, full_window=extended)
            groups = defaultdict(list)
            for i,(w, old) in enumerate(zip(windows, saved, strict=True)):
                if not arm and not extended:
                    check(w, old, results[2*i:2*i+2])
                group = w[0]['dataset']
                if group == 'Wieme':
                    parts = w[0]['file'].split('/')
                    group += '_' + next((x for x in ('NLOS','LOS') if x in parts), 'other')
                for r in results[2*i:2*i+2]:
                    target = r['target']
                    ok = failed = 0
                    for used, (mm, score) in enumerate(samples[i], 1):
                        if mm >= 0 and score >= 500:
                            ok += 1
                        else:
                            failed += 1
                        if ok == target or (not extended and failed == 2):
                            break
                    if r['attempts'] != used or bool(r['valid']) != (ok >= 3):
                        raise ValueError(f'Prefix mismatch {label}/{i}/{target}')
                    error = r['distance_mm']-w[0]['truth_m']*1000 if r['valid'] else None
                    for scope in ('all', group):
                        groups[scope, target].append(error)
            report[label] = {f'{scope}-{target}': metrics(rows) for (scope,target),rows in groups.items()}
    (OUT/'report.json').write_text(json.dumps(report, indent=2, allow_nan=False))
    return report


if __name__ == '__main__':
    compare(prepare())
