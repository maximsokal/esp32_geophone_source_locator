"""Check the stage boundaries and the distinction between rows and attempts."""
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import ble6_window_diagnostics as audit


def test_failed_source_does_not_consume_sidecar_entry():
    cases = [dict(truth_m=1, failed=i == 0) for i in range(5)]
    rows = audit.annotate(cases, [None]*4, [
        (-2147483648, 0, 7, 1, 0), (-2147483648, 0, 2, 0, 0),
        (100, 499, 11, 1, 1), (100, 500, 1, 2, 1)])
    assert [r['stage'] for r in rows] == ['source_failure', 'calibration',
        'no_usable_estimate', 'low_confidence', 'eligible']
    assert audit.measures(rows)['low_reasons'] == {'methods_disagree': 1}
    assert audit.measures(rows)['coverage'] == 2/5


def test_native_scheduler_prefix_and_three_success_minimum(monkeypatch):
    monkeypatch.setattr(audit, 'OUT', audit.series.BUILD / 'test-diagnostics')
    cases = [dict(dataset='OWL', file='a', row=i, truth_m=1) for i in range(40)]
    firmware = []
    for eligible in range(4):
        for i in range(10):
            ok = i < eligible or i >= eligible+2
            firmware.append((1000, 500 if ok else 499, 1 if ok else 7, 1, 1))
    rows = audit.annotate(cases, [None]*40, firmware)
    report = audit.analyze(rows, 'synthetic')['OWL']
    assert report['window_rows']['stages']['eligible'] == 32
    for target in (3, 9):
        assert report[target]['eligible_counts'] == {0:1, 1:1, 2:1, 3:1}
        assert report[target]['outcomes'] == dict(no_eligible_attempt=1, insufficient_samples=2, accepted=1)
        assert report[target]['consumed']['total'] == (12 if target == 3 else 14)


def test_stale_window_rejected():
    window = [dict(dataset='OWL', file='a', row=i, truth_m=1) for i in range(10)]
    saved = dict(dataset='OWL', file='a', first_row=0, last_row=9,
                 modes=[dict(window=0, attempts=3, truth_m=1)])
    with pytest.raises(ValueError, match='mismatch'):
        audit.check(window, saved, [dict(window=0, attempts=2)])
