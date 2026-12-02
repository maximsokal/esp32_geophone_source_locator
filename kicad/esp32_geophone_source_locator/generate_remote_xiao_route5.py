import argparse
import json
import math
from pathlib import Path

import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_relocation as m
import generate_remote_xiao_route6 as r6
import generate_remote_xiao_route12 as r12
import generate_remote_xiao_lower_launches as lower
import generate_remote_xiao_spatial_escape_candidate as spatial
import search_remote_sensor_grid as grid
import verify_remote_xiao_angled_targets as clearance

LAUNCH_SHA = 'e6ebc5d5f2b5e13925c228080ff8a2480e1d3a85'


def geometry(center, source, tangent):
    a = cq.Vector(*source)
    t = cq.Vector(*tangent).normalized()
    prefix = []
    b = spatial.bend(prefix, a, t, cq.Vector(0, -1, 0))
    goal, v, terminal, tip = r6.terminal(center, 315, -23.5)
    reverse = []
    end = spatial.bend(reverse, goal, -v, cq.Vector(0, -1, 0))
    e = reverse[0]
    terminal = [cq.Edge.makeThreePointArc(e.positionAt(1), e.positionAt(.5), e.positionAt(0))] + terminal
    y, z = b.y, b.z
    ey, ez = end.y, end.z
    points = [b.toTuple(), (-23.95, y-1, z), (-20.95, y-4, z),
              (-20.5, y-4, z), (-17.5, y-4, z+3), (-17.5, y-1, z+6),
              (-17.5, y+2, z+9), (-17.5, y+2, ez-3), (-17.5, y-1, ez),
              (-17.5, ey-2, ez), (-20.5, ey-5, ez), (-23.5, ey-2, ez), end.toTuple()]
    dirs = (3, 3, 0, 0, 4, 2, 4, 4, 3, 3, 1, 2, 2)
    segments = [dict(kind='line' if i == j else 'arc', a=list(p), b=list(q), d0=i, d1=j)
                for p, q, i, j in zip(points, points[1:], dirs, dirs[1:])]
    _, middle = grid.build_segments(segments, b.toTuple(), grid.DIRS[3])
    edges = prefix + middle + terminal
    for e, f in zip(edges, edges[1:]):
        if ((e.positionAt(1)-f.positionAt(0)).Length > w.TOL
                or (e.tangentAt(1)-f.tangentAt(0)).Length > w.TOL):
            raise ValueError('Discontinuous route')
    if any(abs(e.radius()-3.) > w.TOL for e in edges if e.geomType() == 'CIRCLE'):
        raise ValueError('Radius drift')
    return (prefix, middle, terminal), tip, sum(e.Length() for e in edges)+.8


def build(root, launch_path, pads_path, pad_report):
    pads = w.load_step(pads_path, r6.PAD_SHA, 17)
    records = lower.m.pinned(pad_report, r6.PAD_REPORT_SHA)['records']
    rec = next(r for r in records if r['id'] == 'JX1:5')
    if rec['sourcePad'] != 'U9:5':
        raise ValueError('Pad identity drift')
    _, source = lower.lower_launch(5)
    sections, tip, length = geometry(rec['candidateContactCenterMm'], source['end'], source['tangent'])
    launch = w.load_step(launch_path, LAUNCH_SHA, 24)
    core, jacket = launch[9:11]
    for section in sections:
        a, t = section[0].positionAt(0), section[0].tangentAt(0)
        env = w.sweep(section, a, t, .35)
        c = w.sweep(section, a, t, .16)
        j = w.one(env.cut(c))
        core, jacket = w.join_contact(core, c), w.join_contact(jacket, j)
    core = w.join_contact(core, tip)
    if w.common(core, jacket) > w.TOL:
        raise ValueError('Material overlap')
    pad = pads[4]
    joined = w.join_contact(pad, tip)
    area = (pad.Area()+tip.Area()-joined.Area())/2
    if abs(area-math.pi*.16**2/.5) > w.TOL:
        raise ValueError('Contact area')
    fixed, _ = r12.scene(root)
    wires = w.load_step(root/m.MECH/'REMOTE_xiao_six_routes_wires_candidate.step', lower.WIRE_SHA, 68)
    fixed = [(n, s) for n, s in fixed if not n.startswith('wires:')]
    fixed.extend((f'wires:{i}', s) for i, s in enumerate(wires))
    omit = ({f'wires:{o+p-1}' for o in (0,31) for p in m.ODD}
            | {f'hardware:{p-1}' for p in m.ODD} | {f'hardware:{i}' for i in range(36,48)})
    fixed = [(n,s) for n,s in fixed if n not in omit]
    for i, pin in enumerate(m.ODD):
        fixed.extend((f'launch:{pin}:{k}', s) for k,s in zip(('metal','copper','insulation','boot'), launch[i*4:i*4+4]))
    fixed.extend((f'pad:{i}',s) for i,s in enumerate(pads))
    for r in records:
        pin = int(r['id'].split(':')[1])
        if pin not in m.ODD or pin == 5:
            continue
        a,t,e,bare = r6.terminal(r['candidateContactCenterMm'], 0 if pin <= 6 else 180)
        fixed.extend([(f'target:{pin}:env',w.sweep(e,a,t,.35)),(f'target:{pin}:tip',bare)])
    cache = clearance.ClearanceCache()
    obs = [(n,s,cache.box(s)) for n,s in fixed]
    checks = 0
    gaps = []
    edges = [e for section in sections for e in section]
    for i, s in enumerate([w.sweep([e],e.positionAt(0),e.tangentAt(0),.35) for e in edges]+[tip]):
        bb = cache.box(s)
        for n,t,tb in obs:
            checks += 1
            d = clearance.bound_gap(bb,tb)
            if d <= w.TOL and w.common(s,t) > w.TOL:
                raise ValueError('Overlap '+str(i)+' '+n)
            if n.startswith(('wires:','launch:','target:')) and not n.startswith('launch:5:'):
                if d < .1:
                    d = cache.gap(s,t)
                if d < .1-w.TOL:
                    raise ValueError('Clearance '+str(i)+' '+n)
                gaps.append(d)
        print('SEGMENT',i,'PASS',flush=True)
    return [core,jacket], dict(status='outer_route_candidate_not_installed', pin=5,
        approachLengthMm=length, lowerLeadMm=2., segmentChecks=checks,
        minimumGapLowerBoundMm=min(gaps), contactAreaMm2=area,
        segmentCount=len(edges), completeRoutesAdded=1, fullAssemblyVerified=False)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--root', type=Path, default=Path(__file__).resolve().parent)
    p.add_argument('--launches', type=Path, required=True)
    p.add_argument('--pads', type=Path, required=True)
    p.add_argument('--pad-report', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    parts, report = build(a.root.resolve(), a.launches, a.pads, a.pad_report)
    a.out.mkdir(parents=True, exist_ok=False)
    dst = a.out/'REMOTE_XIAO_JX1_5_source_connected_candidate.step'
    cq.Compound.makeCompound(parts).exportStep(str(dst), precision_mode=1)
    matches = m.verify_delta_roundtrip(parts,cq.importers.importStep(str(dst)).val().Solids(),{0,1})
    report.update(stepMatches=len(matches),stepBlob=w.git_blob(dst),precisionMode=1)
    (a.out/'report.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(report,indent=2))


if __name__ == '__main__':
    main()
