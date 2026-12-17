"""Audit saved single-direction series. Never write to the source capture or device."""
import csv
import itertools
import json
from collections import Counter

import ble6_series_benchmark as series

replay = series.replay
OUT = series.ROOT / '.test-build/ble-ab'
REASONS = ('unknown', 'ok', 'no_estimate', 'bad_input', 'tones_low', 'sharp_peak',
           'rtt_missing', 'rtt_disagrees', 'rtt_only', 'wide_gap', 'peak_compensated', 'methods_disagree', 'phase_fallback')


def classify(row, record):
    if row.get('failed'):
        return 'source_failure', ''
    mm, confidence, reason, method, valid = record
    if not valid:
        return ('calibration' if method in (1, 2) else 'no_usable_estimate'), ''
    if confidence < 500:
        return 'low_confidence', REASONS[reason]
    return 'eligible', ''


def annotate(cases, raw, firmware):
    rows = series.firmware_rows(cases, raw, firmware)
    records = iter(firmware)
    for case, row in zip(cases, rows, strict=True):
        record = None if case.get('failed') else next(records)
        row['stage'], row['reason'] = classify(case, record)
    return rows


def measures(rows):
    issued = [r for r in rows if r['mm'] >= 0]
    return dict(total=len(rows), stages=Counter(r['stage'] for r in rows),
                low_reasons=Counter(r['reason'] for r in rows if r['reason']),
                coverage=len(issued)/len(rows) if rows else None,
                errors=series.metrics([r['mm']/1000-r['truth_m'] for r in issued]))


def outcome(mode, eligible):
    # The replay uses a single direction. Only full rotation can reject
    # disagreement between directions. Sample trimming can accompany success.
    if mode['valid']:
        return 'accepted'
    if not eligible:
        return 'no_eligible_attempt'
    if eligible < 3:
        return 'insufficient_samples'
    raise ValueError('Unexpected single-direction failure after three eligible samples')


def check(window, saved, results):
    first = window[0]
    if (first['dataset'], first['file'], first['row'], window[-1]['row']) != (
            saved['dataset'], saved['file'], saved['first_row'], saved['last_row']):
        raise ValueError('Window identity mismatch')
    for item, mode in zip(results, saved['modes'], strict=True):
        if any(mode.get(k) != v for k, v in item.items()) or mode['truth_m'] != first['truth_m']:
            raise ValueError(f"Saved scheduler mismatch at {item['window']}")


def analyze(rows, label, saved=None):
    windows, dropped = series.windows(rows)
    results = series.native_windows([[(r['mm'], r['confidence']) for r in w] for w in windows], OUT / label)
    if saved is not None:
        for i, (w, orig) in enumerate(zip(windows, saved, strict=True)):
            check(w, orig, results[2*i:2*i+2])
    groups = {'OWL': lambda r: r['dataset'] == 'OWL'}
    for filename in sorted({r['file'] for r in rows if r['dataset'] == 'OWL'}):
        groups[filename] = lambda r, name=filename: r['dataset'] == 'OWL' and r['file'] == name
    if saved is not None:
        groups['Wieme_NLOS'] = lambda r: r['dataset'] == 'Wieme' and 'NLOS' in r['file'].split('/')
    report = dict(total_windows=len(windows), dropped=dropped)
    with (OUT / (label+'.csv')).open('w', newline='', encoding='utf8') as stream:
        writer = csv.writer(stream)
        writer.writerow(['group', 'file', 'first_row', 'target', 'attempts', 'stages', 'reasons',
                         'eligible', 'samples', 'rejected', 'valid', 'quality'])
        for group, match in groups.items():
            ids = [i for i, w in enumerate(windows) if match(w[0])]
            summary = report[group] = dict(all_rows=measures(list(filter(match, rows))),
                window_rows=measures([r for i in ids for r in windows[i]]))
            for j, target in enumerate((3, 9)):
                used, outcomes, combinations = [], Counter(), Counter()
                eligible_counts = Counter()
                for i in ids:
                    mode = results[2*i+j]
                    prefix = windows[i][:mode['attempts']]
                    used.extend(prefix)
                    stages = [r['stage'] for r in prefix]
                    eligible = stages.count('eligible')
                    eligible_counts[eligible] += 1
                    outcomes[outcome(mode, eligible)] += 1
                    combinations['+'.join(sorted(stages))] += 1
                    if group.endswith('.parquet'):
                        continue
                    writer.writerow([group, prefix[0]['file'], prefix[0]['row'], target, len(prefix),
                        '|'.join(stages), '|'.join(r['reason'] for r in prefix), eligible,
                        mode['samples'], mode['rejected'], mode['valid'], mode['quality']])
                summary[target] = dict(windows=len(ids), outcomes=outcomes, mixes=combinations,
                                       eligible_counts=eligible_counts, consumed=measures(used))
    return report


def main():
    origin = series.BUILD
    saved = json.loads((origin/'windows.json').read_text())
    info = json.loads((origin/'report.json').read_text())
    cases = list(replay.ocm_cases()) + list(replay.wieme_cases())
    start = len(cases)
    for name in ('owl-indoor.parquet', 'owl-outdoor.parquet'):
        cases.extend(itertools.islice(replay.owl_cases(replay.OWL/name, stride=1, include_failures=True),
                                      info['owl_limit']))
    if len(cases) <= start or len(cases) != info['inputs']:
        raise ValueError('Missing or changed inputs')
    base = OUT / 'baseline-iq'
    raw, _ = replay.build_and_replay([c for c in cases if not c.get('failed')], workdir=base)
    for name in ('input.bin', 'output.bin', 'firmware.bin'):
        if replay.sha256(base/name) != replay.sha256(origin/'iq-replay'/name):
            raise ValueError('Replay mismatch in '+name)
    rows = annotate(cases, raw, replay.firmware_results(base))
    report = {'saved_sha256': replay.sha256(origin/'windows.json'),
              'production': analyze(rows, 'production', saved)}
    # Host-only header shadow. Keep the same confidence, rounding, fallback and threshold code.
    control = OUT / 'zero-iq'
    control.mkdir(parents=True, exist_ok=True)
    header = 'nrf_cs_distance_method.h'
    text = (series.ROOT/'nRF54L15/include'/header).read_text()
    define = '#define NRF_CS_PBR_DISTANCE_OFFSET_MM 1800'
    if text.count(define) != 1:
        raise ValueError('Unexpected production offset')
    (control/header).write_text(text.replace(define, define.replace('1800', '0')))
    owl = cases[start:]
    values, _ = replay.build_and_replay([c for c in owl if not c.get('failed')], workdir=control)
    if not values or not (base/'output.bin').read_bytes().endswith((control/'output.bin').read_bytes()):
        raise ValueError('Raw estimates changed')
    zero = annotate(owl, values, replay.firmware_results(control))
    report['zero'] = analyze(zero, 'zero')
    common = [(a,b) for a,b in zip(rows[start:], zero, strict=True) if a['mm'] >= 0 and b['mm'] >= 0]
    if any(a['mm'] != b['mm'] and b['mm']-a['mm'] != 1800 for a,b in common):
        raise ValueError('Unexpected distance shift')
    if not any(b['mm']-a['mm'] == 1800 for a,b in common):
        raise ValueError('Control did not remove the PBR offset')
    report['matched_owl'] = {k: measures([p[i] for p in common]) for i,k in enumerate(('production','zero'))}
    (OUT/'diagnostics.json').write_text(json.dumps(report, indent=2, allow_nan=False))
    print('Verified', len(saved), 'windows')


if __name__ == '__main__':
    main()
