import hashlib
from pathlib import Path
import tempfile
import unittest
import zipfile

import cadquery as cq

import audit_remote_xiao_v16_archive as a


def materials(y, bare=0.):
    v, t = cq.Vector(0,y,0), cq.Vector(1,0,0)
    core = cq.Solid.makeCylinder(.16,10+bare,v,t)
    jacket = cq.Solid.makeCylinder(.35,10,v,t).cut(cq.Solid.makeCylinder(.16,10,v,t))
    return core, jacket


class ArchiveAuditTests(unittest.TestCase):
    def test_content_lookup_and_duplicate_paths(self):
        with tempfile.TemporaryDirectory() as d:
            root=Path(d)
            step=root/'source.step'
            cq.Compound.makeCompound(materials(0)).exportStep(str(step),precision_mode=1)
            data=step.read_bytes(); blob=a.git_blob(data)
            archive=root/'sample.zip'
            with zipfile.ZipFile(archive,'w') as z:
                z.writestr('old/vm/path/a.step',data)
                z.writestr('other/renamed.STP',data)
                z.writestr('irrelevant.txt','not a STEP')
            sha=hashlib.sha256(archive.read_bytes()).hexdigest()
            models,paths=a.load_pinned_steps(archive,sha,{blob:2})
            self.assertEqual(len(models[blob]),2)
            self.assertEqual(len(paths[blob]),2)
            with self.assertRaisesRegex(ValueError,'SHA256'):
                a.load_pinned_steps(archive,'0'*64,{blob:2})
            with self.assertRaisesRegex(ValueError,'Missing pinned'):
                a.load_pinned_steps(archive,sha,{'0'*40:2})
            with self.assertRaisesRegex(ValueError,'solid count'):
                a.load_pinned_steps(archive,sha,{blob:1})

    def test_pair_screen(self):
        rows=a.pair_audit({1:materials(0),3:materials(.75),11:materials(2)})
        self.assertEqual([r['materialChecks'] for r in rows],[4,4,4])
        self.assertEqual([r['compatibleByDistanceScreen'] for r in rows],[False,True,True])

    def test_independent_step_import_identical_conflicts(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)/'same.step'
            group=materials(0)
            cq.Compound.makeCompound(group).exportStep(str(p),precision_mode=1)
            other=cq.importers.importStep(str(p)).val().Solids()
            self.assertFalse(a.pair_audit({1:group,3:other})[0]['compatibleByDistanceScreen'])

    def test_bare_conductor_conflict_not_hidden_by_jacket(self):
        group=materials(0,bare=3.)
        # Second route starts beyond the first jacket but inside its bare core.
        other=tuple(s.translate(cq.Vector(11,0,0)) for s in materials(0))
        self.assertGreater(group[1].distance(other[1]),a.GAP_MM)
        self.assertFalse(a.pair_audit({1:group,3:other})[0]['compatibleByDistanceScreen'])


if __name__ == '__main__':
    unittest.main()
