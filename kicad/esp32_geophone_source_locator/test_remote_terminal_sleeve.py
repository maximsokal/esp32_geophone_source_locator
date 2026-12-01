import tempfile
import unittest
from pathlib import Path

import cadquery as cq
import generate_remote_terminal_sleeve as g


class TerminalSleeveTests(unittest.TestCase):
    def test_valid_single_metal_body(self):
        sleeve = g.build_sleeve()
        self.assertTrue(sleeve.isValid())
        self.assertEqual(len(sleeve.Solids()), 1)
        self.assertAlmostEqual(sleeve.Volume(), (1.12**2 - .68*.76)*5.4, places=6)

    def test_nominal_pin_mating(self):
        result = g.check_mating(g.Parameters(), .64, 6.0)
        self.assertEqual(result['overlapMm3'], 0.0)
        self.assertAlmostEqual(result['engagementMm'], 5.4)
        self.assertAlmostEqual(result['clearanceAcrossXmm'], .04)

    def test_insertion_depth(self):
        self.assertAlmostEqual(g.check_mating(g.Parameters(), .64, 5.0)['engagementMm'], 4.7)
        with self.assertRaises(ValueError):
            g.check_mating(g.Parameters(), .64, 4.79)

    def test_tolerance_corners(self):
        results = g.tolerance_sweep()
        self.assertEqual(len(results), 128)
        self.assertTrue(all(r['overlapMm3'] <= 1e-6 and r['wallMinMm'] >= .14-1e-9 and r['engagementMm'] >= 5.3-1e-9 for r in results))

    def test_reject_oversize_and_nonfinite(self):
        for width in (.70, .60, float('nan'), float('inf')):
            with self.subTest(width=width), self.assertRaises(ValueError):
                g.check_mating(g.Parameters(), width, 6.0)
        with self.assertRaises(ValueError):
            g.check_mating(g.Parameters(outer=.75), .64, 6.0)

    def test_misaligned_pin(self):
        self.assertLessEqual(g.check_mating(g.Parameters(), .64, 6., dx=.015)['overlapMm3'], 1e-6)
        with self.assertRaises(ValueError):
            g.check_mating(g.Parameters(), .64, 6., dx=.03)

    def test_existing_housing_blocked(self):
        self.assertFalse(g.housing_fit(g.Parameters(), .85))
        self.assertTrue(g.housing_fit(g.Parameters(), 1.24))

    def test_step_roundtrip(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'sleeve.step'
            original = g.build_sleeve()
            g.export_checked(original, path)
            restored = cq.importers.importStep(str(path)).val()
            self.assertTrue(restored.isValid())
            self.assertAlmostEqual(restored.Volume(), original.Volume(), places=6)
            self.assertEqual(len(restored.Solids()), 1)
            self.assertLess(restored.intersect(g.make_pin(.64, 6.0)).Volume(), 1e-6)


if __name__ == '__main__':
    unittest.main()
