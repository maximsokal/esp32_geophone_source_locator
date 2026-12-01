import tempfile
import unittest
from pathlib import Path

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


if __name__ == '__main__':
    unittest.main()
