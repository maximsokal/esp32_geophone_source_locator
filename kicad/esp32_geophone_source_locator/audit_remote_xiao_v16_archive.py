"""Read exact V16 inputs independent of the original VM paths.

Recheck archived route candidates, not a routing or assembly acceptance gate.
No archive extraction, no PCB modifications. Candidate STEP pairs are the
archived full copper/jacket bodies; all cross-material distances are checked.
"""
import argparse
import hashlib
import itertools
import json
import math
from pathlib import Path
import tempfile
import zipfile

import cadquery as cq

V16_SHA256 = 'ca49872bc978b0713ae08d51b1892668470353d37b3fa6c59e0126c6c841a046'
WIRE_BLOB = 'fbd02c724e28ef80bf0665f0336fafaf8aabb80a'
CANDIDATE_BLOBS = {1: '8baf5ed2360c2145c0cdf016c983c6103d919229',
                   3: 'a5b64a5a3b7f3507fd0bacfd2e520c4226390609',
                   11: '42a744e23564681c6681f5ec161ce7fa9669390e'}
GAP_MM = .1
TOL = 1e-6


def git_blob(data):
    return hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()


def load_pinned_steps(archive, sha256, counts):
    """Locate models by content, not by environment-specific path."""
    archive = Path(archive)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != sha256:
        raise ValueError('Source archive SHA256 mismatch')
    found = {}
    paths = {}
    with zipfile.ZipFile(archive) as z:
        if z.testzip() is not None:
            raise ValueError('Archive CRC mismatch')
        for entry in z.infolist():
            if entry.is_dir() or Path(entry.filename).suffix.lower() not in ('.step', '.stp'):
                continue
            data = z.read(entry)
            blob = git_blob(data)
            if blob in counts:
                paths.setdefault(blob, []).append(entry.filename)
                found[blob] = data
    if set(found) != set(counts):
        raise ValueError('Missing pinned STEP blobs: '+', '.join(sorted(set(counts)-set(found))))
    result = {}
    with tempfile.TemporaryDirectory() as d:
        for blob, data in found.items():
            path = Path(d)/(blob+'.step')
            path.write_bytes(data)
            model = cq.importers.importStep(str(path)).val()
            solids = model.Solids()
            if (len(solids) != counts[blob] or not model.isValid()
                    or any(not s.isValid() or not math.isfinite(s.Volume()) or s.Volume() <= 0 for s in solids)):
                raise ValueError('Invalid pinned STEP solid count/geometry: '+blob)
            result[blob] = tuple(solids)
    return result, paths


def pair_audit(groups):
    """Check complete material groups without relying on a Boolean union."""
    pairs = []
    for (a, aa), (b, bb) in itertools.combinations(sorted(groups.items()), 2):
        if len(aa) != 2 or len(bb) != 2:
            raise ValueError('Expected two material solids per route')
        gaps = [float(x.distance(y)) for x in aa for y in bb]
        if any(not math.isfinite(g) or g < 0 for g in gaps):
            raise ValueError('Invalid native distance')
        minimum = min(gaps)
        pairs.append({'a': a, 'b': b, 'materialChecks': len(gaps),
                      'minimumNativeDistanceMm': minimum,
                      'compatibleByDistanceScreen': minimum >= GAP_MM+TOL})
    return pairs


def audit(archive):
    counts = {WIRE_BLOB: 68, **{blob: 2 for blob in CANDIDATE_BLOBS.values()}}
    models, paths = load_pinned_steps(archive, V16_SHA256, counts)
    groups = {pin: models[blob] for pin, blob in CANDIDATE_BLOBS.items()}
    pairs = pair_audit(groups)
    return {'status': 'archive_candidate_pair_screen_only_not_assembly_acceptance',
            'cadqueryVersion': cq.__version__, 'sourceSHA256': V16_SHA256,
            'wireGroupSolids': len(models[WIRE_BLOB]), 'blobPaths': paths,
            'candidatePins': sorted(groups), 'pairs': pairs,
            'fullAssemblyVerified': False, 'finalClampDesigned': False}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('archive', type=Path)
    args = p.parse_args()
    print(json.dumps(audit(args.archive), indent=2))


if __name__ == '__main__':
    main()
