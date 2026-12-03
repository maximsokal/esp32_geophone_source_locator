"""Rebuild the exact analytically recovered JX1:9 route from pinned V17 inputs.

The native scene replay is recorded separately. This builder verifies source,
terminal, material and STEP contracts, not full assembly acceptance.
"""
import argparse
import json
import math
from pathlib import Path

import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m
import generate_remote_xiao_route6 as r6

LAUNCH_SHA = 'a81b86fe0a734d680fe3ac8a7608150f9efcab11'
EDGES_SHA = '90588a7f5d725683529c8ee479a5235f32364ee7'
START = (-23.95, 30.003610024378485, 13.0190306627408)
TANGENT = (0., 1., 0.)


def geometry(fixture, pad_record):
    rows = m.pinned(fixture, EDGES_SHA)
    if len(rows) != 16 or pad_record['id'] != 'JX1:9' or pad_record['sourcePad'] != 'U9:14':
        raise ValueError('Unexpected route or pad identity')
    edges = []
    for row in rows:
        a, b, mid = (cq.Vector(*row[k]) for k in ('a', 'b', 'mid'))
        if row['kind'] == 'LINE':
            e = cq.Edge.makeLine(a, b)
        elif row['kind'] == 'CIRCLE':
            e = cq.Edge.makeThreePointArc(a, mid, b)
            if abs(e.radius()-3.) > w.TOL:
                raise ValueError('Radius drift')
        else:
            raise ValueError('Unsupported segment')
        edges.append(e)
    if ((edges[0].positionAt(0)-cq.Vector(*START)).Length > w.TOL
            or (edges[0].tangentAt(0)-cq.Vector(*TANGENT)).Length > w.TOL):
        raise ValueError('Source endpoint drift')
    for a, b in zip(edges, edges[1:]):
        if ((a.positionAt(1)-b.positionAt(0)).Length > w.TOL
                or (a.tangentAt(1)-b.tangentAt(0)).Length > w.TOL):
            raise ValueError('Non-tangent route')
    _, _, terminal, tip = r6.terminal(pad_record['candidateContactCenterMm'], 180, -22.95)
    if ((edges[-1].positionAt(1)-terminal[-1].positionAt(1)).Length > w.TOL
            or (edges[-1].tangentAt(1)-terminal[-1].tangentAt(1)).Length > w.TOL):
        raise ValueError('Terminal drift')
    return edges, tip


def build(fixture, launches, pads_path, pad_report):
    records = m.pinned(pad_report, r6.PAD_REPORT_SHA)['records']
    rec = next(r for r in records if r['id'] == 'JX1:9')
    edges, tip = geometry(fixture, rec)
    src = w.load_step(launches, LAUNCH_SHA, 8)[5:7]
    pads = w.load_step(pads_path, r6.PAD_SHA, 17)
    a, t = edges[0].positionAt(0), edges[0].tangentAt(0)
    env = w.sweep(edges, a, t, .35)
    core = w.sweep(edges, a, t, .16)
    jacket = w.one(env.cut(core))
    parts = [w.join_contact(w.join_contact(src[0], core), tip), w.join_contact(src[1], jacket)]
    if w.common(*parts) > w.TOL:
        raise ValueError('Material overlap')
    pad = pads[13]
    joined = w.join_contact(pad, tip)
    area = (pad.Area()+tip.Area()-joined.Area())/2
    if abs(area-math.pi*.16**2/.5) > w.TOL:
        raise ValueError('Pad contact area drift')
    return parts, dict(status='recovered_route9_geometry_not_release', pin=9,
                       lengthMm=sum(e.Length() for e in edges)+.8, edges=len(edges),
                       contactAreaMm2=area, sourcePad='U9:14', fullAssemblyVerified=False)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--fixture', type=Path, default=Path(__file__).with_name('remote_xiao_route9_recovered_edges.json'))
    p.add_argument('--launches', type=Path, required=True)
    p.add_argument('--pads', type=Path, required=True)
    p.add_argument('--pad-report', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    parts, report = build(a.fixture, a.launches, a.pads, a.pad_report)
    a.out.mkdir(parents=True, exist_ok=False)
    dst = a.out/'REMOTE_XIAO_JX1_9_recovered_candidate.step'
    cq.Compound.makeCompound(parts).exportStep(str(dst), precision_mode=1)
    matches = m.verify_delta_roundtrip(parts, cq.importers.importStep(str(dst)).val().Solids(), {0, 1})
    report.update(stepMatches=len(matches), stepBlob=w.git_blob(dst))
    (a.out/'report.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
