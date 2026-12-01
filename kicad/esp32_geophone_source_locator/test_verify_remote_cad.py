import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import cadquery as cq

from verify_remote_cad import audit


class NativeCADTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        cq.exporters.export(cq.Workplane('XY').box(2, 2, 2), str(self.root / 'box.step'))

    def placement(self, ref, x):
        return {'ref': ref, 'model': 'box.step', 'origin': [x, 0, 0], 'rotationDeg': [0, 0, 0]}

    def compound(self, x):
        a = cq.Workplane('XY').box(2, 2, 2).val()
        b = cq.Workplane('XY').box(2, 2, 2).val().translate((x, 0, 0))
        path = self.root / 'compound.step'
        cq.exporters.export(cq.Compound.makeCompound([a, b]), str(path))
        imported = cq.Compound.makeCompound(cq.importers.importStep(str(path)).vals())
        self.assertEqual(len(imported.Solids()), 2)
        return dict(self.placement('C', 0), model=path.name)

    def test_separated(self):
        result = audit(self.root, [self.placement('A', 0), self.placement('B', 3)], cq)
        self.assertEqual(result['status'], 'native_geometry_screen_pass_not_release')

    def test_touching(self):
        result = audit(self.root, [self.placement('A', 0), self.placement('B', 2)], cq)
        self.assertEqual(result['status'], 'native_geometry_screen_pass_not_release')

    def test_overlap(self):
        result = audit(self.root, [self.placement('A', 0), self.placement('B', 1)], cq)
        self.assertEqual(result['status'], 'blocked')
        self.assertAlmostEqual(result['positiveVolumeIntersections'][0]['volumeMm3'], 4)

    def test_missing(self):
        result = audit(self.root, [self.placement('A', 0), dict(self.placement('B', 3), model='missing.step')], cq)
        self.assertEqual(result['status'], 'blocked')
        self.assertEqual(result['validImports'], 1)

    def test_duplicate(self):
        with self.assertRaises(ValueError):
            audit(self.root, [self.placement('A', 0), self.placement('A', 2)], cq)

    def test_compound_separated(self):
        result = audit(self.root, [self.compound(3)], cq)
        self.assertEqual(result['status'], 'native_geometry_screen_pass_not_release')
        self.assertEqual(result['internalPositiveVolumeIntersections'], [])

    def test_compound_touching(self):
        result = audit(self.root, [self.compound(2)], cq)
        self.assertEqual(result['status'], 'native_geometry_screen_pass_not_release')
        self.assertEqual(result['internalPositiveVolumeIntersections'], [])

    def test_compound_gap(self):
        result = audit(self.root, [self.compound(2.001)], cq)
        self.assertEqual(result['status'], 'native_geometry_screen_pass_not_release')

    def assert_internal_overlap(self, x, volume):
        result = audit(self.root, [self.compound(x)], cq)
        self.assertEqual(result['status'], 'blocked')
        self.assertEqual(result['nativeInternalPairChecks'], 1)
        self.assertEqual(result['positiveVolumeIntersections'], [])
        self.assertEqual(result['validImports'], 1)
        self.assertEqual(len(result['internalPositiveVolumeIntersections']), 1)
        hit = result['internalPositiveVolumeIntersections'][0]
        self.assertEqual((hit['ref'], hit['model'], hit['solidA'], hit['solidB']), ('C', 'compound.step', 0, 1))
        self.assertAlmostEqual(hit['volumeMm3'], volume, places=6)

    def test_compound_overlap(self):
        self.assert_internal_overlap(1, 4)

    def test_compound_coincident(self):
        self.assert_internal_overlap(0, 8)

    def test_compound_small_overlap(self):
        self.assert_internal_overlap(1.999, 0.004)

    def test_compound_boolean_failure(self):
        model = self.compound(1)
        with patch('verify_remote_cad.common_volume', side_effect=RuntimeError('boolean failed')):
            result = audit(self.root, [model], cq)
        self.assertEqual(result['status'], 'blocked')
        self.assertEqual(result['errors'][0]['ref'], 'C')
        self.assertEqual(result['errors'][0]['solidA'], 0)
        self.assertEqual(result['errors'][0]['solidB'], 1)

    def test_cli_blocks_compound_overlap(self):
        model = self.compound(1)
        (self.root / 'remote_stage_5_5_16_report.json').write_text(json.dumps({'preview': {'models': [model], 'remoteModels': 1}}), encoding='utf-8')
        with tempfile.TemporaryDirectory() as output:
            out = Path(output) / 'report.json'
            process = subprocess.run([sys.executable, str(Path(__file__).with_name('verify_remote_cad.py')), '--root', str(self.root), '--out', str(out)], capture_output=True, text=True)
            self.assertEqual(process.returncode, 2, process.stderr)
            result = json.loads(out.read_text(encoding='utf-8'))
            self.assertEqual(result['status'], 'blocked')
            self.assertAlmostEqual(result['internalPositiveVolumeIntersections'][0]['volumeMm3'], 4)


if __name__ == '__main__':
    unittest.main()
