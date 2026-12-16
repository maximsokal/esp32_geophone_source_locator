"""Independent Cartesian oracles and branch/degeneracy checks."""
import itertools
import math
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/"tools"))
import ble6_edge_diagnostics as diag


def test_conflict_has_no_unique_culprit():
    clean, bad, flat, scaled = diag.examples()
    result = diag.analyze(bad)
    assert result["status"] == "conflict"
    assert all(r["conflict"] for r in result["edges"].values())
    assert result["edges"]["03"]["predictions_mm"] == pytest.approx([2000,2982], abs=3)
    row = result["edges"]["34"]
    assert row["status"] == "ambiguous" and row["conflict"]
    assert row["measured_mm"] == 1732
    assert row["predictions_mm"] == pytest.approx([1100,5540], abs=3)
    assert row["errors_mm"][0] == pytest.approx(632, abs=3)
    assert row["errors_mm"][1] < -3700
    assert "culprit" not in result
    assert diag.analyze(clean)["status"] == "compatible"
    assert diag.analyze(flat)["status"] == "ambiguous"
    assert diag.analyze(scaled)["status"] == "compatible"


def test_impossible_triangle_overrides_unresolved_height():
    line = {k: 1000*(int(k[1])-int(k[0])) for k in diag.EDGES}
    line["03"] = 9000
    result = diag.analyze(line)
    assert result["status"] == "conflict"
    assert result["triangle_conflicts"] == ["013", "023", "034"]
    assert not any(row["conflict"] for row in result["edges"].values())


def test_nearly_flat_valid_mesh_remains_ambiguous():
    result = diag.analyze(diag.examples()[2])
    assert result["status"] == "ambiguous"
    assert result["triangle_conflicts"] == []


def test_triangle_equality_includes_uncertainty_on_all_three_sides():
    line = {k: 1000*(int(k[1])-int(k[0])) for k in diag.EDGES}
    line["04"] = 4003
    # At radius 1 the two short sides can grow by 1 each and the long
    # side can shrink by 1. Equality permits a collinear arrangement.
    assert diag.analyze(line, 1)["status"] == "ambiguous"
    assert diag.analyze(line, math.nextafter(1, 0))["status"] == "conflict"


def test_excluded_value_cannot_select_a_branch():
    for sample in diag.examples()[:2]:
        baseline = diag.analyze(sample)
        for key, old in baseline["edges"].items():
            changed = dict(sample)
            changed[key] += 900
            new = diag.analyze(changed)["edges"][key]
            assert old["predictions_mm"] == new["predictions_mm"]
            assert old["bounds_mm"] == new["bounds_mm"]


def test_same_cycle_and_out_of_order_are_not_fresh():
    clean, bad, *_ = diag.examples()
    def cycle(n, data):
        return dict(cycle=n, distances_mm=data)
    for n in (1,0):
        with pytest.raises(ValueError):
            diag.history([cycle(1,bad),cycle(n,bad)])
    results = diag.history([cycle(1,bad),cycle(2,bad),cycle(3,clean),cycle(4,bad),cycle(6,bad)])
    assert [r["edges"]["34"]["conflict_run"] for r in results] == [1,2,0,1,1]


def test_random_embeddable_shapes_and_degeneracies():
    import random
    rng = random.Random(542)
    for _ in range(25):
        points = [[rng.randrange(-3000,3001) for _ in range(3)] for _ in range(5)]
        d = {str(i)+str(j):round(math.dist(points[i],points[j])) for i,j in itertools.combinations(range(5),2)}
        r = diag.analyze(d)
        assert r["status"] != "conflict"
        for key,row in r["edges"].items():
            if row["bounds_mm"]:
                exact = math.dist(points[int(key[0])],points[int(key[1])])
                assert any(lo <= exact <= hi for lo,hi in row["bounds_mm"])
    line = {k:1000*(int(k[1])-int(k[0])) for k in d}
    assert diag.analyze(line)["status"] == "ambiguous"
    for value in (math.nan,math.inf,-1,0,None,True):
        with pytest.raises(ValueError):
            diag.analyze(dict(line,**{"01":value}))
    with pytest.raises(ValueError):
        diag.analyze({})


def test_large_input_uncertainty_does_not_create_a_vote():
    _, bad, *_ = diag.examples()
    result = diag.analyze(bad, radius=750)
    assert result["status"] == "ambiguous"
    assert all(not row["conflict"] for row in result["edges"].values())


def test_cli_rejects_duplicate_keys_and_exports_both_branches(tmp_path, monkeypatch):
    import csv
    import json
    path = tmp_path/"cycles.json"
    monkeypatch.setattr(sys, "argv", ["diag", str(path), "--out", str(tmp_path), "--radius-mm", "0.5"])
    bad = diag.examples()[1]
    payload = json.dumps([dict(cycle=9, distances_mm=bad)])
    path.write_text(payload.replace('"03":', '"03": 2000, "03":'))
    with pytest.raises(SystemExit) as exc:
        diag.main()
    assert exc.value.code == 2
    assert not (tmp_path/"edges.json").exists()
    path.write_text(payload)
    diag.main()
    rows = list(csv.DictReader((tmp_path/"edges.csv").read_text().splitlines()))
    assert len(rows) == 10
    assert rows[-1]["edge"] == "34" and rows[-1]["mesh"] == "conflict"
    assert "status" not in rows[-1]
    assert rows[-1]["branch_status"] == "ambiguous" and rows[-1]["conflict_run"] == "1"
    assert float(rows[-1]["same_error_mm"]) > 600
    assert float(rows[-1]["opposite_error_mm"]) < -3700
