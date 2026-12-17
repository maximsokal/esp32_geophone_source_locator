"""Compare the historical f890063 replay and current nRF estimator on paired inputs."""
import itertools
import json
import math
from collections import Counter

import ble6_research_replay as replay


def compare(name, rows, root):
    counts = Counter()
    errors = {k: [] for k in ('legacy', 'current', 'common_legacy', 'common_current', 'added', 'lost')}
    batches = []
    while batch := list(itertools.islice(rows, 16000)):
        counts['source'] += len(batch)
        cases = [row for row in batch if not row.get('failed')]
        counts['source_failed'] += len(batch) - len(cases)
        if not cases:
            continue
        work = root / name / str(len(batches))
        replay.build_and_replay(cases, workdir=work)
        batches.append({'rows': len(cases), 'input_sha256': replay.sha256(work/'input.bin')})
        for case, old, new in zip(cases, replay.firmware_results(work, historical=True),
                                  replay.firmware_results(work), strict=True):
            truth = case['truth_m']
            if not math.isfinite(truth):
                raise ValueError('Missing reference distance')
            counts['replayed'] += 1
            accepted = []
            for key, result in (('legacy', old), ('current', new)):
                mm, confidence, reason, method, valid = result
                keep = valid and confidence >= 500
                accepted.append(keep)
                if keep:
                    errors[key].append(abs(mm / 1000 - truth))
                if reason == 12:
                    assert method == 2 and not keep
                    counts['fallback'] += 1
            if all(accepted):
                for key in ('legacy', 'current'):
                    errors['common_'+key].append(errors[key][-1])
            elif accepted[1]:
                errors['added'].append(errors['current'][-1])
            elif accepted[0]:
                errors['lost'].append(errors['legacy'][-1])
        print(name, counts, flush=True)
    result = dict(counts)
    for k, values in errors.items():
        result[k] = {'n': len(values), 'p95_abs_m': replay.percentile(values, .95),
                     'over_2m': sum(e > 2 for e in values)}
    for k in ('legacy', 'current'):
        result[k]['accepted_fraction'] = result[k]['n'] / counts['replayed']
    print(name, result, flush=True)
    (root / (name+'.json')).write_text(json.dumps(result | {'batches': batches}, indent=2))


if __name__ == '__main__':
    root = replay.ROOT / '.test-build/ble6-policy-comparison'
    compare('wieme', replay.wieme_cases(), root)
    for name in ('owl-indoor', 'owl-outdoor'):
        compare(name, replay.owl_cases(replay.OWL / (name+'.parquet'), stride=1, include_failures=True), root)
