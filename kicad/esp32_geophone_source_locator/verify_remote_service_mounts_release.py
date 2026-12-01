import argparse
import hashlib
import json
import math
from pathlib import Path

import cadquery as cq

from generate_service_mounts import MOUNTS, NEW, MECH, box, cyl, overlap

TOL = 1e-6
BLOBS = {
    NEW[0]: 'a8d2d2208c0c2ee1cafc563d17a5ef8d40802370',
    NEW[1]: '35ee30beb35de59f93c717760b00a5ac8695ccbb',
    NEW[2]: '3ffb913f6b8d9eefd8c924fc671e475ed390445b',
}


def blob(path):
    data = path.read_bytes()
    return hashlib.sha1(b'blob ' + str(len(data)).encode() + b'\0' + data).hexdigest()


def load(root, name, count):
    path = root / MECH / (name + '.step')
    if blob(path) != BLOBS[name]:
        raise ValueError('STEP blob changed: ' + name)
    shape = cq.Compound.makeCompound(cq.importers.importStep(str(path)).vals())
    solids = shape.Solids()
    if not shape.isValid() or len(solids) != count or any(not s.isValid() or not math.isfinite(s.Volume()) or s.Volume() <= 0 for s in solids):
        raise ValueError('Invalid STEP solids: ' + name)
    return shape


def audit(root):
    case = load(root, NEW[0], 1)
    brackets = dict(zip((m[0] for m in MOUNTS), load(root, NEW[1], 18).Solids()))
    screws = dict(zip((m[0] for m in MOUNTS), load(root, NEW[2], 18).Solids()))
    old = []
    for sign in (-1, 1):
        for y, z in [(-35, 38.5), (35, 38.5), (-33, 9.8), (-6, 9.8), (8, 9.8), (33, 9.8)]:
            old.append((f'old_head_{sign}_{y}_{z}', box((min(sign*27, sign*28.2), y-2, z-2, max(sign*27, sign*28.2), y+2, z+2))))
    old.extend([('antenna_envelope', box((-36, -27, 14, -21, -21, 113))),
                ('USB_plug_envelope', box((-21.4, 32.8788, 21.64, -16.2, 40, 32.04))),
                ('RJ45_envelope', box((-8.5, 19, 6, 8.5, 40, 19.6)))])
    heads, tools, engagement = {}, {}, []
    for n, axis, sign, u, z, _ in MOUNTS:
        wall = 27 if axis == 'x' else 40
        heads[n] = cyl(1.99, 2, axis, sign, u, z, wall+2)
        tools[n] = cyl(3, 22, axis, sign, u, z, wall+22)
        shaft = cyl(1, 4, axis, sign, u, z, wall)
        bore = cyl(1, 2.4, axis, sign, u, z, wall-2)
        pilot = cyl(.8, 2.4, axis, sign, u, z, wall-2)
        ring = bore.cut(pilot)
        if abs(overlap(shaft, screws[n])-shaft.Volume()) > TOL or brackets[n].distance(bore) > TOL:
            raise ValueError('Unexpected solid ordering or axis: ' + n)
        engagement.append({'name': n, 'shaftInBracketMm3': overlap(shaft, brackets[n]),
                           'boreVoidMm3': bore.Volume()-overlap(bore, brackets[n]), 'boreVolumeMm3': bore.Volume(),
                           'missingPretapAnnulusMm3': ring.Volume()-overlap(ring, brackets[n]),
                           'engagementMm': 2, 'turnsNominal': 5, 'remainingDepthMm': .4})
    driver = []
    for n, tool in tools.items():
        obstacles = [('case', case)] + [(k, v) for k, v in heads.items() if k != n] + old
        def hits(shape):
            result = []
            for k, v in obstacles:
                common = overlap(shape, v)
                if common > TOL:
                    result.append([k, common])
            return result
        driver.append({'name': n, 'toolHits': hits(tool), 'headHits': hits(heads[n]),
                       'minHeadToOtherNewHeadMm': min(heads[n].distance(v) for k, v in heads.items() if k != n)})
    # Source XIAO U9 pad 8: circular castellated contact, size 1.27, drill 0.7,
    # board-local transform (source Y-originY, source X-originX, Z); then world RY +90.
    # Copper thickness 0.035 mm is a conservative nominal assumption, not a measured stackup.
    y, z = 12.3165, 18.0
    outer = cq.Solid.makeCylinder(.635, .035, cq.Vector(-22.035, y, z), cq.Vector(1, 0, 0))
    inner = cq.Solid.makeCylinder(.35, .035, cq.Vector(-22.035, y, z), cq.Vector(1, 0, 0))
    ring = outer.cut(inner)
    clipped = ring.intersect(box((-22.035, 9, 18, -21.999999, 33, 36)))
    bracket = brackets['XIAO_lower_0']
    pad = {'ref': 'U9.8', 'net': 'D7_RX', 'unclippedAnnulusCommonMm3': overlap(bracket, ring),
           'clippedAnnulusCommonMm3': overlap(bracket, clipped), 'clippedAnnulusDistanceMm': bracket.distance(clipped),
           'screwDistanceMm': screws['XIAO_lower_0'].distance(clipped), 'nominalCopperThicknessMm': .035}
    return {'status': 'blocked_electrical_isolation_and_thread_specification', 'nativeImports': {NEW[0]: 1, NEW[1]: 18, NEW[2]: 18},
            'driver': driver, 'thread': engagement, 'padCounterexample': pad,
            'limitations': ['Driver corridor is a nominal cylinder; actual handle, connectors and full assembly not imported.',
                            'Thread envelope does not specify material, thread profile, tolerances, torque or strength.',
                            'Castellated pad is a nominal source-derived counterexample, not a physical continuity measurement.',
                            'Do not fabricate or energize.']}


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--root', type=Path, default=Path(__file__).resolve().parent)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    root, out = a.root.resolve(), a.out.resolve()
    if out.exists() or out.is_relative_to(root):
        p.error('Output must be new and outside source directory')
    try:
        result = audit(root)
    except Exception as exc:
        result = {'status': 'blocked', 'errors': [str(exc)]}
    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open('x', encoding='utf-8') as stream:
        json.dump(result, stream, indent=2)
        stream.write('\n')
    return 2


if __name__ == '__main__':
    raise SystemExit(main())
