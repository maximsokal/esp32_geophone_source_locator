import argparse
import json
import math
from pathlib import Path


def bounds_overlap(a, b):
    return all(min(hi, other_hi) - max(lo, other_lo) > 1e-7 for lo, hi, other_lo, other_hi in ((a.xmin, a.xmax, b.xmin, b.xmax), (a.ymin, a.ymax, b.ymin, b.ymax), (a.zmin, a.zmax, b.zmin, b.zmax)))


def common_volume(a, b):
    volume = a.intersect(b).Volume()
    if not math.isfinite(volume) or volume < -1e-7:
        raise ValueError('Invalid common volume')
    return volume


def load_model(root, model, cq):
    path = (root / model['model']).resolve()
    if not path.is_relative_to(root) or not path.is_file():
        raise ValueError('Missing or external STEP: ' + str(path))
    shapes = cq.importers.importStep(str(path)).vals()
    if not shapes:
        raise ValueError('Empty STEP: ' + str(path))
    solid = cq.Compound.makeCompound(shapes)
    if not solid.Solids() or not solid.isValid() or any(not s.isValid() or not math.isfinite(s.Volume()) or s.Volume() <= 0 for s in solid.Solids()):
        raise ValueError('Invalid STEP solids: ' + str(path))
    rotation = model['rotationDeg']
    origin = model['origin']
    if len(rotation) != 3 or len(origin) != 3 or not all(math.isfinite(n) for n in rotation + origin):
        raise ValueError('Invalid transform: ' + model['ref'])
    for axis, angle in zip(((1, 0, 0), (0, 1, 0), (0, 0, 1)), rotation):
        if angle:
            solid = solid.rotate((0, 0, 0), axis, angle)
    return solid.translate(tuple(origin))


def audit(root, models, cq):
    if not models or len({m['ref'] for m in models}) != len(models):
        raise ValueError('Missing or duplicate assembly references')
    valid, errors, collisions, internal = [], [], [], []
    internal_checked = 0
    for model in models:
        try:
            shape = load_model(root, model, cq)
            valid.append((model['ref'], shape, shape.BoundingBox()))
            solids = [(s, s.BoundingBox()) for s in shape.Solids()]
            for i, (solid, bounds) in enumerate(solids):
                for j in range(i):
                    other, other_bounds = solids[j]
                    if not bounds_overlap(bounds, other_bounds):
                        continue
                    internal_checked += 1
                    pair = {'ref': model['ref'], 'model': model['model'], 'solidA': j, 'solidB': i}
                    try:
                        volume = common_volume(solid, other)
                        if volume > 1e-6:
                            internal.append(dict(pair, volumeMm3=volume))
                    except Exception as exc:
                        errors.append(dict(pair, error=str(exc)))
        except Exception as exc:
            errors.append({'ref': model['ref'], 'error': str(exc)})
    checked = 0
    for i, (ref, shape, bounds) in enumerate(valid):
        for other, other_shape, other_bounds in valid[:i]:
            if not bounds_overlap(bounds, other_bounds):
                continue
            checked += 1
            try:
                volume = common_volume(shape, other_shape)
                if volume > 1e-6:
                    collisions.append({'a': ref, 'b': other, 'volumeMm3': volume})
            except Exception as exc:
                errors.append({'a': ref, 'b': other, 'error': str(exc)})
    return {'status': 'blocked' if errors or collisions or internal else 'native_geometry_screen_pass_not_release', 'placements': len(models), 'validImports': len(valid), 'nativePairChecks': checked, 'nativeInternalPairChecks': internal_checked, 'errors': errors, 'positiveVolumeIntersections': collisions, 'internalPositiveVolumeIntersections': internal, 'limitations': ['No automatic exemptions for intentional mating overlap', 'Inter- and intra-placement collision screen; physical tolerances and connectedness require separate review', 'Solid indices are zero-based within imported STEP placement', 'Bounding-box overlap threshold 1e-7 mm and common-volume threshold 1e-6 mm3', 'Manifest XYZ rotations applied sequentially; verify against actual KiCad rendering', 'No ERC, DRC, mechanical strength, tool or physical assembly approval']}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    root = args.root.resolve()
    out = args.out.resolve()
    if out.exists() or out.is_relative_to(root):
        parser.error('Output must be new and outside the source directory')
    out.parent.mkdir(parents=True, exist_ok=True)
    try:
        import cadquery as cq
        report = json.loads((root / 'remote_stage_5_5_16_report.json').read_text(encoding='utf-8'))
        models = report['preview']['models']
        if len(models) != report['preview']['remoteModels']:
            raise ValueError('Manifest placement count mismatch')
        result = audit(root, models, cq)
    except Exception as exc:
        result = {'status': 'blocked', 'errors': [str(exc)]}
    with out.open('x', encoding='utf-8') as stream:
        json.dump(result, stream, indent=2)
        stream.write('\n')
    return 2 if result['status'] == 'blocked' else 0


if __name__ == '__main__':
    raise SystemExit(main())
