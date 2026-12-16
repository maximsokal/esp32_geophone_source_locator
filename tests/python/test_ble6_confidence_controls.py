import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import ble6_confidence_controls as controls


def test_unconditional_hits_and_strict_gross_threshold():
    stats = controls.metrics([None, 400, -400, 401, 2000, -2001])
    assert stats['coverage'] == 5 / 6
    assert stats['hit_rate'] == 2 / 6
    assert stats['gross_gt2m'] == 1
    assert controls.metrics([None])['p95_mm'] is None


def test_end_of_window_finalizes_without_fabricating_retry():
    bad, ok = (-1, 0), (1500, 500)
    samples = [[bad]*7+[ok]*3, [bad]*8+[ok]*2, [ok]*3+[bad]*7]
    native = controls.series.native_windows
    early = native(samples, controls.OUT/'test-early')
    full = native(samples, controls.OUT/'test-full', full_window=True)
    assert [r['valid'] for r in early] == [0,0,0,0,1,1]
    assert [r['valid'] for r in full] == [1,1,0,0,1,1]
    assert [r['attempts'] for r in full] == [10,10,10,10,3,10]
    assert full[1]['distance_mm'] == 1500 and full[1]['samples'] == 3
