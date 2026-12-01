import argparse
import json
import math
import re
from pathlib import Path

import cadquery as cq

from verify_remote_cad import audit, common_volume

TOL = 1e-6
CASE = 'REMOTE_case_captive_nut_candidate'
LOWER = 'REMOTE_lower_PCB_seats_candidate'
UPPER = 'REMOTE_upper_module_seats_candidate'
LOOSE = 'REMOTE_other_loose_stops_candidate'
BOARD = 'remote_main_gnd_zone_candidate.kicad_pcb'
CURRENT_STEP = '3dmodels/mechanical/REMOTE_case_integrated_seats_candidate.step'
BRIDGES = {'indicator_left_front_lower_bridge', 'indicator_right_front_lower_bridge'}
ENDS = {f'main_end_stop_{x}_{y}' for x in (-20, 20) for y in (-37.5, 37.5)}


def group(recipes, name, count):
    parts = recipes[name]['parts']
    if len(parts) != count or len({p['name'] for p in parts}) != count:
        raise ValueError('Unexpected recipe group: ' + name)
    return parts


def prism(part):
    points = part['poly']
    x, y = sorted({p[0] for p in points}), sorted({p[1] for p in points})
    z, h = part['z'], part['h']
    if len(points) != 4 or len(x) != 2 or len(y) != 2 or set(map(tuple, points)) != {(a, b) for a in x for b in y} or h <= 0 or not all(map(math.isfinite, [*x, *y, z, h])):
        raise ValueError('Invalid rectangular prism: ' + part['name'])
    return cq.Solid.makeBox(x[1] - x[0], y[1] - y[0], h, cq.Vector(x[0], y[0], z))


def one_solid(shape):
    if not shape.isValid() or len(shape.Solids()) != 1 or not math.isfinite(shape.Volume()) or shape.Volume() <= 0:
        raise ValueError('Expected valid single connected solid')
    return shape


def fuse(parts):
    shapes = [prism(part) for part in parts]
    body = one_solid(shapes[0].fuse(*shapes[1:]).clean())
    if abs(body.Volume() - sum(s.Volume() for s in shapes)) > TOL:
        raise ValueError('Unexpected union volume')
    return body


def equal_geometry(a, b):
    if abs(a.Volume() - b.Volume()) > TOL or a.cut(b).Volume() > TOL or b.cut(a).Volume() > TOL:
        raise ValueError('Imported STEP differs from reconstructed source geometry')


def load_step(path):
    return one_solid(cq.Compound.makeCompound(cq.importers.importStep(str(path)).vals()))


def board_sweep(text):
    if len(re.findall(r'\(layer\s+"Edge\.Cuts"\)', text)) != 2:
        raise ValueError('Unexpected Edge.Cuts; re-review board contour')
    rect = re.findall(r'\(gr_rect\s+\(start\s+([\d.-]+)\s+([\d.-]+)\)\s+\(end\s+([\d.-]+)\s+([\d.-]+)\)', text)
    circle = re.findall(r'\(gr_circle\s+\(center\s+([\d.-]+)\s+([\d.-]+)\)\s+\(end\s+([\d.-]+)\s+([\d.-]+)\)', text)
    thickness = re.findall(r'\(general\s+\(thickness\s+([\d.]+)\)', text)
    if len(rect) != 1 or len(circle) != 1 or thickness != ['1.6'] or tuple(map(float, rect[0])) != (25.5, 12.5, 74.5, 87.5) or tuple(map(float, circle[0])) != (50, 50, 63, 50):
        raise ValueError('PCB outline, aperture or thickness changed; re-review transform')
    # Union of the substrate positions from installed underside z=4.4 to above rim z=44.
    return one_solid(cq.Solid.makeBox(49, 75, 42, cq.Vector(-24.5, -37.5, 4.4)).cut(cq.Solid.makeCylinder(13, 42, cq.Vector(0, 0, 4.4))))


def compare(root, candidate_step=None):
    recipes = json.loads((root / 'remote_stage_5_5_16_hardware_recipes.json').read_text(encoding='utf-8'))
    case = group(recipes, CASE, 81)
    lower = group(recipes, LOWER, 8)
    upper = group(recipes, UPPER, 8)
    loose = group(recipes, LOOSE, 16)
    ends = [p for p in loose if p['name'] in ENDS]
    bridges = [p for p in loose if p['name'] in BRIDGES]
    if len(ends) != 4 or len(bridges) != 2:
        raise ValueError('Retainer names changed')
    sweep = board_sweep((root / BOARD).read_text(encoding='utf-8'))
    current = load_step(root / CURRENT_STEP)
    equal_geometry(current, fuse(case + lower + upper))
    six_fixed = fuse(case + lower + upper + ends + bridges)
    alternate = fuse(case + lower + ends)
    before = common_volume(current, sweep)
    after_six = common_volume(six_fixed, sweep)
    alternative_overlap = common_volume(alternate, sweep)
    result = {'status': 'blocked' if before > TOL else 'straight_bare_board_screen_pass_not_release', 'currentSweepOverlapMm3': before, 'sixMoreFixedSweepOverlapMm3': after_six, 'alternateSweepOverlapMm3': alternative_overlap, 'upperSeatHits': [{'name': p['name'], 'volumeMm3': common_volume(prism(p), sweep)} for p in upper], 'bridgeHits': [{'name': p['name'], 'volumeMm3': common_volume(prism(p), sweep)} for p in bridges], 'endStopHits': [{'name': p['name'], 'volumeMm3': common_volume(prism(p), sweep)} for p in ends], 'rearPostDistancesMm': [{'name': p['name'], 'distanceMm': current.distance(prism(p))} for p in loose if p['name'].startswith('indicator_rear_post_')], 'alternateVolumeMm3': alternate.Volume(), 'alternateSolidCount': len(alternate.Solids()), 'limitations': ['Bare board outline with circular aperture; no components, cables, fasteners or alternative insertion motion tested', 'Alternate case detaches eight previously integrated upper seats and leaves two bridges detachable; no released assembly change', 'Zero swept common volume is not a manufacturing or physical assembly approval']}
    if candidate_step is not None:
        cq.exporters.export(alternate, str(candidate_step))
        imported = load_step(candidate_step)
        equal_geometry(alternate, imported)
        gate = audit(candidate_step.parent, [{'ref': 'REMOTE_service_alternate', 'model': candidate_step.name, 'origin': [0, 0, 0], 'rotationDeg': [0, 0, 0]}], cq)
        if gate['status'] != 'native_geometry_screen_pass_not_release' or gate['validImports'] != 1:
            raise ValueError('Alternate STEP CAD gate failed')
        result['alternateStepGate'] = gate
        result['alternateRoundtripSweepOverlapMm3'] = common_volume(imported, sweep)
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--candidate-step', type=Path)
    args = parser.parse_args()
    root = args.root.resolve()
    out = args.out.resolve()
    step = args.candidate_step.resolve() if args.candidate_step else None
    if any(p.exists() or p.is_relative_to(root) for p in (out, step) if p is not None) or (step is not None and (step.suffix.lower() != '.step' or step == out)):
        parser.error('Outputs must be new, distinct and outside source directory')
    out.parent.mkdir(parents=True, exist_ok=True)
    if step is not None:
        step.parent.mkdir(parents=True, exist_ok=True)
    try:
        result = compare(root, step)
    except Exception as exc:
        result = {'status': 'blocked', 'errors': [str(exc)]}
    with out.open('x', encoding='utf-8') as stream:
        json.dump(result, stream, indent=2)
        stream.write('\n')
    return 2 if result['status'] == 'blocked' else 0


if __name__ == '__main__':
    raise SystemExit(main())
