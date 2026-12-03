"""Reproduce the mutually compatible V17 JX1:7/9 launch candidates.

Requires the exact V16 KiCad archive contents, not just a source checkout.
No final clamp, complete-route, motion or fabrication acceptance is implied.
"""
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
import generate_remote_xiao_spatial_escape_candidate as spatial
import generate_remote_xiao_split_launches as split
import generate_remote_xiao_staggered_launches as st

WIRE_SHA = 'fbd02c724e28ef80bf0665f0336fafaf8aabb80a'
HARDWARE_SHA = 'ccc4f3d618c1198eabbef40b435886d1910ff2e6'
OMIT_WIRES = {6, 8, 37, 39}
OMIT_HARDWARE = {6, 8, 39, 40}


def make(pin):
    if pin not in (7, 9):
        raise ValueError('Expected JX1:7 or JX1:9')
    parts, a, t, area = split.make(45, 0)
    clip = h.box(-1.4, -2, 0, 2, 2, 8)
    old = w.one(split.baseline()['metal'].intersect(clip))
    stem = w.one(parts['metal'].intersect(clip))
    check = cr.pin_screen(parts)
    if (old.cut(stem).Volume() > w.TOL or stem.cut(old).Volume() > w.TOL
            or check['metalPinOverlapMm3'] > w.TOL
            or check['copperPinOverlapMm3'] > w.TOL
            or check['metalPinDistanceMm'] > w.TOL):
        raise ValueError('Mating geometry changed')
    rec = next(r for r in placement.pin_manifest() if r['ref'] == 'JX1' and r['pin'] == pin)
    shift = cq.Vector(*rec['origin'])
    parts = {k: s.translate(shift) for k, s in parts.items()}
    a = a + shift
    start = a + t * .5
    lead = [cq.Edge.makeLine(a, start)]
    direction = cq.Vector(0, -1 if pin == 7 else 1, 0)
    edges = []
    end = spatial.bend(edges, start, t, direction)
    end = w.line(edges, end, end + direction * .4)
    for e, f in zip(lead + edges, (lead + edges)[1:]):
        if ((e.positionAt(1)-f.positionAt(0)).Length > w.TOL
                or (e.tangentAt(1)-f.tangentAt(0)).Length > w.TOL):
            raise ValueError('Non-tangent launch')
    for section in (lead, edges):
        a0, t0 = section[0].positionAt(0), section[0].tangentAt(0)
        env = w.sweep(section, a0, t0, .35)
        if any(w.common(env, s) > w.TOL for s in parts.values()):
            raise ValueError('Own launch overlap')
        core = w.sweep(section, a0, t0, .16)
        jacket = w.one(env.cut(core))
        parts['copper'] = w.join_contact(parts['copper'], core)
        parts['insulation'] = w.join_contact(parts['insulation'], jacket)
    if any(w.common(s, u) > w.TOL for s, u in itertools.combinations(parts.values(), 2)):
        raise ValueError('Material overlap')
    return parts, dict(pin=pin, crimpAngle=45, azimuth=0, start=start.toTuple(),
                       end=end.toTuple(), direction=direction.toTuple(),
                       lengthMm=sum(e.Length() for e in edges),
                       radiusMm=edges[0].radius(), metalContactAreaMm2=area)


def retained(root):
    fixed, _ = r12.scene(root)
    fixed = [(n, s) for n, s in fixed if not n.startswith(('wires:', 'hardware:'))]
    wires = w.load_step(root/m.MECH/'REMOTE_xiao_eight_routes_outer_candidate.step', WIRE_SHA, 68)
    hardware = w.load_step(root/m.MECH/'REMOTE_xiao_outer_crimps_no_clamp_candidate.step', HARDWARE_SHA, 42)
    fixed.extend((f'wires:{i}', s) for i, s in enumerate(wires) if i not in OMIT_WIRES)
    fixed.extend((f'hardware:{i}', s) for i, s in enumerate(hardware) if i not in OMIT_HARDWARE)
    return [(n, s, w.bbox(s)) for n, s in fixed]


def build(root):
    scene = retained(root)
    groups, records = {}, []
    for pin in (7, 9):
        parts, record = make(pin)
        checks, gap = st.check_retained(parts, scene)
        record.update(retainedChecks=checks, gapLowerBoundMm=gap)
        groups[pin] = parts
        records.append(record)
    gap = st.pair(groups[7], groups[9])
    values = [groups[pin][k] for pin in (7, 9) for k in split.KINDS]
    return values, dict(status='revised_79_launch_candidates_not_release', records=records,
                        sceneBodies=len(scene), pairGapLowerBoundMm=gap, pairMaterialChecks=16,
                        completeRoutesAdded=0, finalClampDesigned=False, fullAssemblyVerified=False)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--root', type=Path, default=Path(__file__).resolve().parent)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    values, report = build(a.root.resolve())
    a.out.mkdir(parents=True, exist_ok=False)
    dst = a.out/'REMOTE_XIAO_revised_79_launches_candidate.step'
    cq.Compound.makeCompound(values).exportStep(str(dst), precision_mode=1)
    matches = m.verify_delta_roundtrip(values, cq.importers.importStep(str(dst)).val().Solids(), set(range(8)))
    report.update(stepMatches=len(matches), stepBlob=w.git_blob(dst))
    (a.out/'report.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
