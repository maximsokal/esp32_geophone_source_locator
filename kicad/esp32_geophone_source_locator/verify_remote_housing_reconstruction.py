import argparse
import hashlib
import json
import math
from pathlib import Path

import cadquery as cq

MODEL = 'REMOTE_side_exit_socket_housings_reconstructed_candidate.step'
SHA = '65b0bc9d9ba54445838a83bacb52395f2f7b2491'
SOURCE_VOLUME = 1250.6718276178935
TOL = 1e-5


def blob(path):
    data = path.read_bytes()
    return hashlib.sha1(b'blob ' + str(len(data)).encode() + b'\0' + data).hexdigest()


def bounds(s):
    b = s.BoundingBox()
    return tuple(round(v, 5) for v in (b.xmin, b.ymin, b.zmin, b.xmax, b.ymax, b.zmax))


def verify(path, expected):
    if blob(path) != SHA:
        raise ValueError('Reconstructed housing STEP hash mismatch')
    q = cq.Compound.makeCompound(cq.importers.importStep(str(path)).vals())
    solids = q.Solids()
    if not q.isValid() or len(solids) != 24 or len(expected) != 24 or abs(q.Volume() - SOURCE_VOLUME) > TOL:
        raise ValueError('Housing population or volume mismatch')
    by_bounds = {bounds(s): s for s in solids}
    if len(by_bounds) != 24 or set(by_bounds) != {bounds(s) for s in expected}:
        raise ValueError('Housing positions mismatch')
    results = []
    for a in expected:
        b = by_bounds[bounds(a)]
        va, vb = a.Volume(), b.Volume()
        v = a.intersect(b).Volume()
        if not a.isValid() or not b.isValid() or not all(math.isfinite(x) for x in (va, vb, v)) or min(va, vb) <= 0 or abs(va-v) > TOL or abs(vb-v) > TOL:
            raise ValueError('Housing Boolean comparison failed')
        results.append({'bounds': bounds(a), 'sourceVolumeMm3': va, 'importVolumeMm3': vb, 'commonMm3': v})
    return {'status': 'reconstructed_geometry_matches_generator_not_original_blob', 'solidCount': 24, 'volumeMm3': q.Volume(), 'comparisons': results}


def expected_parts():
    import generate_remote_terminal_placement as p
    import generate_remote_socket_housing as h
    pins = p.pin_manifest()
    parts = []
    for (ref, _), (cols, rows) in zip(h.SOCKETS, p.PATTERNS):
        group = [pin for pin in pins if pin['ref'] == ref]
        if len(group) != cols * rows:
            raise ValueError('Pin population mismatch')
        base, cap, locks = p.socket_housing(cols, rows, group)
        parts.extend(s.translate(group[0]['origin']) for s in (base, cap, *locks))
    return parts


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--root', type=Path, default=Path(__file__).resolve().parent)
    a = p.parse_args()
    print(json.dumps(verify(a.root / '3dmodels/mechanical' / MODEL, expected_parts()), indent=2))


if __name__ == '__main__':
    main()
