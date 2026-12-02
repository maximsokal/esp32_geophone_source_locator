import argparse
import itertools
import json
from pathlib import Path

import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_socket_housing as h
import generate_remote_terminal_crimp as cr
import generate_remote_terminal_placement as placement
import generate_remote_xiao_relocation as m
import generate_remote_xiao_route12 as r12
import generate_remote_xiao_split_launches as split
import generate_remote_xiao_staggered_launches as st

PRIOR_SHA = '19dd57c3d0fcd516bf9bea44975ed2066418332f'
WIRE_SHA = 'b227db2fada15970fde280b736171f3d55ec89df'


def lower_launch(pin):
    if pin not in (5, 9):
        raise ValueError('Unexpected lower launch pin')
    parts, a, t, area = split.make(45, split.ASSIGNMENT[pin])
    clip = h.box(-1.4, -2, 0, 2, 2, 8)
    old = w.one(split.baseline()['metal'].intersect(clip))
    stem = w.one(parts['metal'].intersect(clip))
    pin_check = cr.pin_screen(parts)
    if (old.cut(stem).Volume() > w.TOL or stem.cut(old).Volume() > w.TOL
            or pin_check['metalPinOverlapMm3'] > w.TOL
            or pin_check['copperPinOverlapMm3'] > w.TOL
            or pin_check['metalPinDistanceMm'] > w.TOL):
        raise ValueError('Mating geometry changed')
    rec = next(r for r in placement.pin_manifest() if r['ref'] == 'JX1' and r['pin'] == pin)
    shift = cq.Vector(*rec['origin'])
    parts = {k: s.translate(shift) for k, s in parts.items()}
    a = a + shift
    b = a + t * 2.
    edges = [cq.Edge.makeLine(a, b)]
    envelope = w.sweep(edges, a, t, .35)
    core = w.sweep(edges, a, t, .16)
    jacket = w.one(envelope.cut(core))
    parts['copper'] = w.join_contact(parts['copper'], core)
    parts['insulation'] = w.join_contact(parts['insulation'], jacket)
    if any(w.common(s, u) > w.TOL for s, u in itertools.combinations(parts.values(), 2)):
        raise ValueError('Material overlap')
    return parts, dict(pin=pin, crimpAngle=45, azimuth=split.ASSIGNMENT[pin],
                       start=a.toTuple(), end=b.toTuple(), tangent=t.toTuple(),
                       lengthMm=2., contactAreaMm2=area)


def build(root, prior):
    fixed, _ = r12.scene(root)
    wires = w.load_step(root / m.MECH / 'REMOTE_xiao_six_routes_wires_candidate.step', WIRE_SHA, 68)
    fixed = [(n, s) for n, s in fixed if not n.startswith('wires:')]
    fixed.extend((f'wires:{i}', s) for i, s in enumerate(wires))
    omit = ({f'wires:{o + p - 1}' for o in (0, 31) for p in m.ODD}
            | {f'hardware:{p - 1}' for p in m.ODD}
            | {f'hardware:{i}' for i in range(36, 48)})
    fixed = [(n, s, w.bbox(s)) for n, s in fixed if n not in omit]
    old = w.load_step(prior, PRIOR_SHA, 24)
    groups = {p: dict(zip(split.KINDS, old[i*4:i*4+4])) for i, p in enumerate(m.ODD)}
    records = []
    for pin in (5, 9):
        groups[pin], rec = lower_launch(pin)
        records.append(rec)
    pairs = [st.pair(a, b) for a, b in itertools.combinations(groups.values(), 2)]
    retained = [st.check_retained(parts, fixed) for parts in groups.values()]
    return [s for parts in groups.values() for s in parts.values()], dict(
        status='lower_launch_candidates_not_installed', records=records,
        retainedChecks=sum(n for n, _ in retained),
        retainedGapLowerBoundMm=min(g for _, g in retained),
        pairChecks=len(pairs), pairGapLowerBoundMm=min(pairs),
        omittedOldBodies=sorted(omit), bracketsChanged=False,
        completeRoutesAdded=0, finalClampDesigned=False)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--root', type=Path, default=Path(__file__).resolve().parent)
    p.add_argument('--prior', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    parts, report = build(a.root.resolve(), a.prior)
    a.out.mkdir(parents=True, exist_ok=False)
    dst = a.out / 'REMOTE_XIAO_lower_launch_candidates.step'
    cq.Compound.makeCompound(parts).exportStep(str(dst), precision_mode=1)
    matches = m.verify_delta_roundtrip(parts, cq.importers.importStep(str(dst)).val().Solids(), set(range(24)))
    report.update(stepMatches=len(matches), stepBlob=w.git_blob(dst))
    (a.out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
