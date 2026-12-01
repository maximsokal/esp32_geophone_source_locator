import argparse
import json
import math
from pathlib import Path

import cadquery as cq

from verify_remote_cad import audit


MODEL = '3dmodels/mechanical/REMOTE_case_integrated_seats_candidate.step'
GROUPS = {'REMOTE_case_captive_nut_candidate': 81,
          'REMOTE_lower_PCB_seats_candidate': 8,
          'REMOTE_upper_module_seats_candidate': 8}
VOLUME_TOL = 1e-6


def make_prism(part):
    points = part['poly']
    x, y = sorted({p[0] for p in points}), sorted({p[1] for p in points})
    if len(points) != 4 or len(x) != 2 or len(y) != 2 or set(map(tuple, points)) != {(a, b) for a in x for b in y}:
        raise ValueError('Not a rectangular prism: ' + part['name'])
    z, h = part['z'], part['h']
    if not all(map(math.isfinite, [*x, *y, z, h])) or h <= 0:
        raise ValueError('Invalid prism: ' + part['name'])
    return cq.Solid.makeBox(x[1] - x[0], y[1] - y[0], h, cq.Vector(x[0], y[0], z))


def require_one_solid(shape):
    if not shape.isValid() or len(shape.Solids()) != 1 or not math.isfinite(shape.Volume()) or shape.Volume() <= 0:
        raise ValueError('Expected one valid connected solid')


def require_equal_geometry(a, b):
    if abs(a.Volume() - b.Volume()) > VOLUME_TOL or abs(a.cut(b).Volume()) > VOLUME_TOL or abs(b.cut(a).Volume()) > VOLUME_TOL:
        raise ValueError('Positive-volume geometry difference')


def build(recipes):
    parts = []
    for name, count in GROUPS.items():
        group = recipes[name]['parts']
        if len(group) != count:
            raise ValueError('Recipe count mismatch: ' + name)
        parts.extend(group)
    if len({p['name'] for p in parts}) != len(parts):
        raise ValueError('Duplicate recipe name')
    shapes = [make_prism(p) for p in parts]
    body = shapes[0].fuse(*shapes[1:]).clean()
    require_one_solid(body)
    if abs(body.Volume() - sum(s.Volume() for s in shapes)) > VOLUME_TOL:
        raise ValueError('Source prisms overlap or geometry lost')
    for part, shape in zip(parts, shapes):
        if abs(shape.intersect(body).Volume() - shape.Volume()) > VOLUME_TOL:
            raise ValueError('Missing source geometry: ' + part['name'])
    return body


def verify(root, path, body):
    result = cq.Compound.makeCompound(cq.importers.importStep(str(path)).vals())
    require_one_solid(result)
    require_equal_geometry(body, result)
    gate = audit(root, [{'ref': 'REMOTE_case_integrated_seats_candidate', 'model': str(path.relative_to(root)), 'origin': [0, 0, 0], 'rotationDeg': [0, 0, 0]}], cq)
    if gate['status'] != 'native_geometry_screen_pass_not_release' or gate['validImports'] != 1:
        raise ValueError('CAD gate failed: ' + json.dumps(gate))
    return gate


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parent)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--check', action='store_true')
    mode.add_argument('--out', type=Path)
    args = parser.parse_args()
    root = args.root.resolve()
    body = build(json.loads((root / 'remote_stage_5_5_16_hardware_recipes.json').read_text(encoding='utf-8')))
    if args.check:
        path = root / MODEL
        gate = verify(root, path, body)
    else:
        path = args.out.resolve()
        if path.exists() or path.is_relative_to(root) or path.suffix.lower() != '.step':
            parser.error('Output must be a new STEP path outside source directory')
        path.parent.mkdir(parents=True, exist_ok=True)
        cq.exporters.export(body, str(path))
        gate = verify(path.parent, path, body)
    print(json.dumps({'status': 'pass_candidate_only', 'solidCount': len(body.Solids()), 'volumeMm3': body.Volume(), 'boundsMm': [body.BoundingBox().xlen, body.BoundingBox().ylen, body.BoundingBox().zlen], 'cadGate': gate}, indent=2))


if __name__ == '__main__':
    main()
