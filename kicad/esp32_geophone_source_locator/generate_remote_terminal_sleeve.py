import argparse
import itertools
import json
import math
from dataclasses import dataclass
from pathlib import Path

import cadquery as cq


@dataclass(frozen=True)
class Parameters:
    outer: float = 1.12
    bore_x: float = .68
    bore_y: float = .76
    length: float = 5.4
    offset: float = .3


def validate(p):
    values = (p.outer, p.bore_x, p.bore_y, p.length, p.offset)
    if not all(math.isfinite(n) and n > 0 for n in values):
        raise ValueError('Invalid sleeve dimensions')
    if (p.outer - max(p.bore_x, p.bore_y)) / 2 < .14 - 1e-9:
        raise ValueError('Insufficient metal wall')


def build_sleeve(p=Parameters()):
    validate(p)
    return (cq.Workplane('XY').workplane(offset=p.offset)
            .rect(p.outer, p.outer).rect(p.bore_x, p.bore_y)
            .extrude(p.length).val())


def make_pin(width, depth, dx=0., dy=0.):
    if not all(math.isfinite(v) for v in (width, depth, dx, dy)) or width <= 0 or depth <= 0:
        raise ValueError('Invalid pin dimensions')
    return cq.Workplane('XY').center(dx, dy).rect(width, width).extrude(depth).val()


def check_mating(p, width, depth, dx=0., dy=0.):
    validate(p)
    if not math.isfinite(width) or not .63 <= width <= .65:
        raise ValueError('Pin width outside assumed range')
    if not math.isfinite(depth) or not 0 < depth <= 6.1:
        raise ValueError('Invalid insertion depth')
    engagement = min(p.length, depth - p.offset)
    if engagement < 4.5 - 1e-9:
        raise ValueError('Insufficient geometric engagement')
    pin = make_pin(width, depth, dx, dy)
    sleeve = build_sleeve(p)
    overlap = sleeve.intersect(pin).Volume()
    clearance_x = p.bore_x - width - 2 * abs(dx)
    clearance_y = p.bore_y - width - 2 * abs(dy)
    if not math.isfinite(overlap) or overlap > 1e-6 or min(clearance_x, clearance_y) < -1e-9:
        raise ValueError('Pin interference')
    return dict(overlapMm3=overlap, engagementMm=engagement,
                clearanceAcrossXmm=clearance_x, clearanceAcrossYmm=clearance_y,
                wallMinMm=(p.outer-max(p.bore_x,p.bore_y))/2)


def tolerance_sweep():
    return [dict(check_mating(Parameters(outer, bx, by, length, offset), width, depth),
                 outerMm=outer, boreXmm=bx, boreYmm=by, pinMm=width,
                 lengthMm=length, offsetMm=offset, pinDepthMm=depth)
            for outer, bx, by, width, length, offset, depth in itertools.product(
                (1.10,1.14),(.67,.69),(.75,.77),(.63,.65),(5.35,5.45),(.25,.35),(5.9,6.1))]


def housing_fit(p, cavity):
    validate(p)
    if not math.isfinite(cavity) or cavity <= 0:
        raise ValueError('Invalid housing cavity')
    return cavity >= p.outer + .10 - 1e-9


def export_checked(shape, path):
    if not shape.isValid() or len(shape.Solids()) != 1:
        raise ValueError('Invalid metal solid')
    cq.exporters.export(shape, str(path))
    restored = cq.importers.importStep(str(path)).val()
    if not restored.isValid() or len(restored.Solids()) != 1 or abs(restored.Volume()-shape.Volume()) > 1e-6:
        raise ValueError('STEP roundtrip failed')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    p = Parameters()
    sleeve = build_sleeve(p)
    export_checked(sleeve, args.out / 'REMOTE_female_terminal_sleeve_candidate.step')
    report = dict(stage='5.5.17.4.1', status='rigid_geometry_candidate_not_release',
                  cadquery=cq.__version__, dimensions=vars(p), volumeMm3=sleeve.Volume(),
                  nominal=check_mating(p,.64,6.), toleranceCorners=tolerance_sweep(),
                  existingHousingFit=housing_fit(p,.85), proposedHousingFit=housing_fit(p,1.24),
                  limits=['Clearance envelope only; no spring force or electrical contact verified',
                          'Assumed dimensions and tolerance bands, not vendor part',
                          'No housing, crimp, harness or assembly integration in this slice'])
    (args.out / 'remote_stage_5_5_17_4_1_report.json').write_text(json.dumps(report, indent=2)+'\n')


if __name__ == '__main__':
    main()
