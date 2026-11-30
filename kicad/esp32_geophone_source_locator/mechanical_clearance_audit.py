"""Static mechanical study checks; not a CAD collision or fabrication gate."""
import math
import re
from pathlib import Path
from activate_vendor_models import spans, validate_step

EPS = 1e-6


def numbers(values, count):
    if len(values) != count or any(isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v) for v in values):
        raise ValueError('invalid numeric coordinates')
    return tuple(values)


def rectangle(values):
    x1, y1, x2, y2 = numbers(values, 4)
    if x1 >= x2 or y1 >= y2:
        raise ValueError('invalid rectangle')
    return x1, y1, x2, y2


def obstruction_list(items, access):
    a = rectangle(access['boundsMm'])
    result = []
    for item in items:
        if item['group'] != access['scope'] or item['reference'] == access['ref']:
            continue
        b = rectangle(item['envelopeMm'])
        if min(a[2], b[2]) - max(a[0], b[0]) > EPS and min(a[3], b[3]) - max(a[1], b[1]) > EPS:
            result.append(item['reference'])
    return sorted(result)


def validate_corridors(items, accesses):
    refs = {x['reference']: x['group'] for x in items}
    if len(refs) != len(items):
        raise ValueError('duplicate inventory reference')
    seen = set()
    for access in accesses:
        ref = access['ref']
        access_id = access.get('id', ref)
        if not isinstance(access_id, str) or not access_id or access_id in seen or refs.get(ref) != access['scope']:
            raise ValueError(f'invalid connector owner: {ref}')
        seen.add(access_id)
        actual = obstruction_list(items, access)
        if actual != sorted(access['intersectsFootprintEnvelopes']):
            raise ValueError(f'obstruction mismatch: {ref}')
        expected = 'candidate_obstructed' if actual else 'no_planar_component_obstruction_wall_opening_unverified'
        if access['clearanceStatus'] != expected:
            raise ValueError(f'invalid clearance status: {ref}')


def nodes(text, kind):
    return [text[a:b] for a, b in spans(text) if re.match(r'\(' + kind + r'\s', text[a:b])]


def one(text, kind):
    found = nodes(text, kind)
    if len(found) != 1:
        raise ValueError(f'expected one {kind} node')
    return found[0]


def parse_footprints(board):
    result = {}
    for fp in nodes(board, 'footprint'):
        refs = [m.group(1) for p in nodes(fp, 'property') if (m := re.match(r'\(property\s+"Reference"\s+"([^"]+)"', p))]
        if len(refs) != 1 or refs[0] in result:
            raise ValueError('missing or duplicate footprint reference')
        at = tuple(map(float, one(fp, 'at')[3:-1].split()))
        if len(at) not in (2, 3):
            raise ValueError('invalid footprint pose')
        at = numbers(at if len(at) == 3 else at + (0,), 3)
        models = []
        for model in nodes(fp, 'model'):
            m = re.match(r'\(model\s+"\$\{KIPRJMOD\}/([^"]+)"', model)
            if not m:
                raise ValueError('nonlocal model path')
            transforms = [numbers(tuple(map(float, one(one(model, kind), 'xyz')[4:-1].split())), 3) for kind in ('offset', 'scale', 'rotate')]
            if any(v <= 0 for v in transforms[1]):
                raise ValueError('invalid scale')
            models.append((m.group(1), *transforms))
        if not models:
            raise ValueError(f'missing model: {refs[0]}')
        result[refs[0]] = (at, tuple(models))
    return result


def close(a, b):
    return len(a) == len(b) and all(abs(x-y) <= 1e-4 for x, y in zip(a, b))


def validate_preview(root, inventory, seed, preview, battery_poses, z_offsets, cases, position_overrides=None):
    position_overrides = position_overrides or {}
    refs = {x['reference'] for x in inventory}
    if len(refs) != len(inventory) or set(seed) != refs or set(preview) != refs | set(cases) or refs & set(cases):
        raise ValueError('preview reference mismatch')
    if not set(z_offsets) <= refs or not set(battery_poses) <= refs or not set(position_overrides) <= refs or set(battery_poses) & set(position_overrides):
        raise ValueError('unknown transform override')
    root = Path(root).resolve()
    paths = {m[0] for _, models in preview.values() for m in models}
    for name in paths:
        path = (root / name).resolve()
        if not path.is_relative_to(root) or '..' in Path(name).parts or not path.is_file():
            raise ValueError(f'missing or unsafe model: {name}')
        validate_step(path)
    for item in inventory:
        ref = item['reference']
        at, models = seed[ref]
        if not close(at[:2], item['positionMm']):
            raise ValueError(f'seed position mismatch: {ref}')
        expected_at = (*position_overrides[ref], at[2]) if ref in position_overrides else at
        if ref in battery_poses:
            pose = battery_poses[ref]
            expected_at = (*pose['positionMm'], pose['angle'])
        expected_models = tuple((p, (o[0], o[1], z_offsets.get(ref, o[2])), s, r) for p, o, s, r in models)
        actual_at, actual_models = preview[ref]
        if not close(actual_at, expected_at) or actual_models != expected_models:
            raise ValueError(f'preview pose or model mismatch: {ref}')
    for ref, (at, models) in cases.items():
        actual_at, actual_models = preview[ref]
        if not close(actual_at, at) or actual_models != models:
            raise ValueError(f'case pose or model mismatch: {ref}')


def remote_preview_inventory(items, study):
    """Apply mechanical-only translations; electrical inventory stays unchanged."""
    result = []
    overrides = {}
    deltas = study['positionDeltasMm']
    seen = {group: set() for group in ('REMOTE_1', 'REMOTE_2', 'REMOTE_3', 'REMOTE_4')}
    for item in items:
        group = item['group']
        if group == 'MAIN':
            result.append(item)
            continue
        if group not in seen:
            raise ValueError('unknown remote group')
        index = int(group.split('_')[1])
        ref = item['reference']
        canonical = ref if index == 1 else re.sub(r'\d+$', lambda m: str(int(m.group()) - index * 1000), ref)
        if canonical in seen[group]:
            raise ValueError('duplicate remote canonical reference')
        seen[group].add(canonical)
        dx, dy = numbers(deltas.get(canonical, [0, 0]), 2)
        x, y = numbers(item['positionMm'], 2)
        x1,y1,x2,y2 = rectangle(item['envelopeMm'])
        position = [round(x+dx, 4), round(y+dy, 4)]
        bounds = [round(x1+dx, 4), round(y1+dy, 4), round(x2+dx, 4), round(y2+dy, 4)]
        result.append(dict(item, positionMm=position, envelopeMm=bounds))
        if dx or dy:
            overrides[ref] = position
    if any(len(refs) != 29 or refs != seen['REMOTE_1'] for refs in seen.values()) or not set(deltas) <= seen['REMOTE_1']:
        raise ValueError('remote layout reference mismatch')
    return result, overrides


def main_preview_inventory(items, study, battery):
    """Mechanical-only MAIN positions and installed battery projections."""
    positions = study['positionsMm']
    fixed = set(study['fixedPanelRefs'])
    main = {i['reference']: i for i in items if i['group'] == 'MAIN'}
    cells = battery['poses']
    if len(main) != 51 or set(cells) != {'BT1', 'BT2'} or set(positions) | fixed | set(cells) != set(main) or set(positions) & fixed or (set(positions) | fixed) & set(cells):
        raise ValueError('MAIN layout reference mismatch')
    holder = battery['holderRef']
    if holder not in positions or set(battery['holderLocalPositionsMm']) != set(cells):
        raise ValueError('battery holder reference mismatch')
    overrides, result = {}, []
    for item in items:
        ref = item['reference']
        if item['group'] != 'MAIN':
            result.append(item)
            continue
        x,y = numbers(item['positionMm'], 2)
        x1,y1,x2,y2 = rectangle(item['envelopeMm'])
        if ref in cells:
            p = cells[ref]
            px,py = numbers(p['positionMm'], 2)
            hx,hy = numbers(positions[holder], 2)
            dx,dy = numbers(battery['holderLocalPositionsMm'][ref], 2)
            if p['angle'] != 90 or not close((px,py), (hx+dx,hy+dy)):
                raise ValueError(f'battery pose mismatch: {ref}')
            length,diameter = numbers([battery['lengthMm'], battery['diameterMm']], 2)
            if length <= 0 or diameter <= 0:
                raise ValueError('invalid battery dimensions')
            bounds = [px-length/2,py-diameter/2,px+length/2,py+diameter/2]
        elif ref in positions:
            px,py = numbers(positions[ref], 2)
            dx,dy = px-x,py-y
            bounds = [x1+dx,y1+dy,x2+dx,y2+dy]
            overrides[ref] = [px,py]
        else:
            px,py = x,y
            bounds = [x1,y1,x2,y2]
        result.append(dict(item, positionMm=[px,py], envelopeMm=[round(v,4) for v in bounds]))
    return result, overrides
