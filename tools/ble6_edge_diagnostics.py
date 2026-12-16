"""Offline K5 distance-only leave-one-edge-out diagnostic. Never edits a mesh.

Input is one fixed deployment, in acquisition order. See adjacent ble6-edge-diagnostics.md.
The half-width is a bound supplied by the caller, not a fitted accuracy estimate.
"""
import argparse
import csv
from itertools import combinations
import json
import math
from pathlib import Path

from mpmath.ctx_iv import MPIntervalContext

IV = MPIntervalContext()
IV.dps = 30
EDGES = tuple(a+b for a, b in combinations("01234", 2))


def examples():
    """Synthetic distances in mm from the four/five node C regression."""
    points = [(0,0,0), (1125,0,1800), (1125,0,-1800), (-1000,math.sqrt(3)*1000,0),
              (-244.03709115774,2948.16,974.47345399414)]
    flat = [(0,0,0), (3000,0,1), (0,4000,-1), (3100,4400,2), (1000,1500,0)]

    def ranges(p, scale=1):
        return {k: round(scale*math.dist(p[int(k[0])], p[int(k[1])])) for k in EDGES}

    clean = ranges(points)
    return clean, dict(clean, **{'03':2500}), ranges(flat), ranges(points, 1.25)


class Indeterminate(Exception):
    pass


def predict(edge, distances, radius):
    """Two trilaterations on the same triangle, using only the other nine lengths."""
    u, v = edge
    anchors = [n for n in '01234' if n not in edge]

    def length(i, j):
        return distances[''.join(sorted((i,j)))]

    # Pick the longest base, independently of the held-out edge.
    a, b = max(combinations(anchors, 2), key=lambda ab: length(*ab))
    c, = set(anchors) - {a,b}

    def branches(width):
        def d(i, j):
            return IV.mpf(length(i,j)) + IV.mpf([-width,width])

        def positive_root(square):
            if square.a <= 0:
                raise Indeterminate
            h = IV.sqrt(square)
            if h.b-h.a >= h.a:
                raise Indeterminate
            return h

        base = d(a,b)
        if base.a <= 0:
            raise Indeterminate

        def x(k):
            return (d(a,k)**2 + base**2 - d(b,k)**2)/(2*base)

        cx = x(c)
        cy = positive_root(d(a,c)**2 - cx**2)

        def locate(k):
            px = x(k)
            py = (d(a,k)**2 + d(a,c)**2 - d(c,k)**2 - 2*px*cx)/(2*cy)
            height = positive_root(d(a,k)**2 - px**2 - py**2)
            return px, py, height

        x1, y1, h1 = locate(u)
        x2, y2, h2 = locate(v)
        planar = (x1-x2)**2 + (y1-y2)**2
        return [IV.sqrt(planar + z**2) for z in (h1-h2, h1+h2)]

    try:
        nominal = [float(value.mid) for value in branches(0)]
    except Indeterminate:
        return [], []
    try:
        # Round exported interval endpoints outwards on conversion to binary64.
        bounds = [[math.nextafter(float(t.a), -math.inf), math.nextafter(float(t.b), math.inf)]
                  for t in branches(radius)]
    except Indeterminate:
        return nominal, []
    return nominal, bounds


def analyze(distances, radius=0.5):
    if not isinstance(distances, dict) or set(distances) != set(EDGES):
        raise ValueError('Expected the ten canonical edges 01 ... 34')
    if any(type(v) is not int or not 0 < v <= 2147483647 for v in distances.values()):
        raise ValueError('Distances must be positive integer millimetres')
    if type(radius) not in (float, int) or not math.isfinite(radius) or radius < 0.5:
        raise ValueError('Include at least the 0.5 mm quantization bound')
    # A triangle is impossible only if the shortest possible long side
    # exceeds the sum of the two largest possible short sides. Compare
    # the exact supplied radius without rounding at equality.
    numerator, denominator = radius.as_integer_ratio()
    triangle_conflicts = []
    for a, b, c in combinations("01234", 3):
        x, y, z = sorted((distances[a+b], distances[a+c], distances[b+c]))
        if (z-x-y)*denominator > 3*numerator:
            triangle_conflicts.append(a+b+c)

    edges = {}
    for key in EDGES:
        values, bounds = predict(key, distances, radius)
        m = distances[key]
        measured = IV.mpf(m) + IV.mpf([-radius,radius])
        # No branch selection using the test distance. Both are reported even
        # if one matches. A conflict is evidence about the entire set only.
        matches = [lo <= measured.b and hi >= measured.a for lo, hi in bounds]
        conflict = bool(bounds) and not any(matches)
        edges[key] = dict(measured_mm=m, predictions_mm=values, bounds_mm=bounds,
                          errors_mm=[m-x for x in values], conflict=conflict, matches=matches,
                          status='ambiguous', reason='two_branches' if bounds else 'unstable_or_infeasible')
    if triangle_conflicts or any(r['conflict'] for r in edges.values()):
        status = 'conflict'
    elif any(sum(r['matches']) != 1 for r in edges.values()):
        status = 'ambiguous'
    else:
        status = 'compatible'
    return dict(status=status, radius_mm=radius, edges=edges,
                triangle_conflicts=triangle_conflicts)


def history(cycles, radius=0.5):
    if not isinstance(cycles, list):
        raise ValueError('Expected a JSON array of cycles')
    results = []
    last = None
    for cycle in cycles:
        if not isinstance(cycle, dict) or not {'cycle', 'distances_mm'} <= cycle.keys():
            raise ValueError('Missing cycle or distances_mm')
        n = cycle['cycle']
        if type(n) is not int or n < 0 or (last is not None and n <= last):
            raise ValueError('Expected distinct increasing cycle numbers')
        current = analyze(cycle['distances_mm'], radius)
        current['cycle'] = n
        for key, row in current['edges'].items():
            prior = results[-1]['edges'][key] if last is not None and n == last+1 else None
            row['conflict_run'] = 0
            if row['conflict']:
                row['conflict_run'] = 1 + (prior['conflict_run'] if prior else 0)
        results.append(current)
        last = n
    if not results:
        raise ValueError('No cycles')
    return results


def unique_fields(pairs):
    fields = dict(pairs)
    if len(fields) != len(pairs):
        raise ValueError('Repeated JSON field')
    return fields


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path, help='JSON array of cycles for one fixed deployment')
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--radius-mm', type=float, required=True)
    args = parser.parse_args()
    try:
        data = json.loads(args.input.read_text(encoding='utf8'), object_pairs_hook=unique_fields)
        results = history(data, args.radius_mm)
    except ValueError as exc:
        parser.error(str(exc))
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out/'edges.json').write_text(json.dumps(results, indent=2, allow_nan=False))
    with (args.out/'edges.csv').open('w', newline='') as stream:
        writer = csv.writer(stream)
        writer.writerow(['cycle','mesh','edge','branch_status','reason','measured_mm',
                         'same_mm','opposite_mm','same_error_mm','opposite_error_mm',
                         'conflict','conflict_run'])
        for r in results:
            for k,e in r['edges'].items():
                writer.writerow([r['cycle'],r['status'],k,e['status'],e['reason'],e['measured_mm'],
                    *(e['predictions_mm'] or [None,None]),*(e['errors_mm'] or [None,None]),
                    e['conflict'],e['conflict_run']])
            print(r['cycle'], r['status'])


if __name__ == '__main__':
    main()
