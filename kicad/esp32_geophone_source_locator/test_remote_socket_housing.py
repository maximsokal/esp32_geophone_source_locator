import tempfile
import unittest
from pathlib import Path

import cadquery as cq
import generate_remote_socket_housing as g


class SocketHousingTests(unittest.TestCase):
    def test_four_housing_patterns(self):
        for cols, rows in ((2, 6), (1, 6), (1, 2), (5, 1)):
            base, cap, locks = g.build_housing(cols, rows)
            self.assertTrue(all(s.isValid() and len(s.Solids()) == 1 for s in (base, cap, *locks)))
            self.assertEqual(g.overlap(base, cap), 0)
            self.assertAlmostEqual(cap.BoundingBox().zmax, 7.6)

    def test_contact_spring_states(self):
        unloaded = g.build_contact(.29)
        mated = g.build_contact(.32)
        pin = g.pin(.64)
        self.assertGreater(g.overlap(unloaded, pin), 0)
        self.assertLess(g.overlap(mated, pin), 1e-6)
        self.assertLess(mated.distance(pin), 1e-7)
        self.assertEqual(len(mated.Solids()), 1)

    def test_spring_width_extremes(self):
        for width in (.63, .64, .65):
            self.assertLess(g.overlap(g.build_contact(width / 2), g.pin(width)), 1e-6)
        with self.assertRaises(ValueError):
            g.build_contact(.40)

    def test_leaf_free_end_not_fused_to_sleeve(self):
        free_tip_wall = g.box(-.34,.38,.3,.34,.56,4.7)
        for half_gap in (.29,.315,.32,.325):
            self.assertLess(g.overlap(g.leaf(half_gap,1),free_tip_wall),1e-6)
            self.assertGreater(g.overlap(g.leaf(half_gap,1),g.build_sleeve()),1e-6)

    def test_dielectric_separation(self):
        base, cap, _ = g.build_housing(1,2)
        lower_wall = g.box(-.5,.62,.3,.5,1.92,4.7)
        upper_wall = g.box(-.5,.825,6.3,.5,1.715,7.5)
        self.assertAlmostEqual(g.overlap(base,lower_wall),lower_wall.Volume(),places=6)
        self.assertAlmostEqual(g.overlap(cap,upper_wall),upper_wall.Volume(),places=6)

    def test_crimp_chamber_and_pin_isolation(self):
        base, cap, _ = g.build_housing(1, 2)
        cavity = g.box(-.825,-.825,6.2,.825,.825,7.6)
        self.assertLess(g.overlap(cap, cavity), 1e-6)
        self.assertLess(g.overlap(cap, g.pin(.64)), 1e-6)
        self.assertAlmostEqual(g.PITCH-g.CHAMBER, .89)

    def test_positive_axial_retention(self):
        base, cap, locks = g.build_housing(1, 2)
        contact = g.build_contact(.32)
        self.assertLess(g.overlap(base, contact)+g.overlap(cap, contact), 1e-6)
        self.assertGreater(g.overlap(base, contact.translate((0,0,-.2))), 0)
        self.assertGreater(g.overlap(cap, contact.translate((0,0,.2))), 0)
        for lock in locks:
            self.assertLess(g.overlap(base,lock)+g.overlap(cap,lock), 1e-6)
            self.assertGreater(g.overlap(cap.translate((0,0,.1)),lock), 0)

    def test_mount_screen(self):
        report = g.mount_screen()
        self.assertEqual(len(report), 6)
        self.assertTrue(all(not r['hits'] and r['minGapMm'] > 0 for r in report))
        self.assertTrue(any(r['hits'] for r in g.mount_screen(8.8)))

    def test_tolerance_stack(self):
        r = g.tolerance_stack()
        self.assertGreater(r['minCavityFitMm'], 0)
        self.assertGreater(r['minWallMm'], 0)
        self.assertGreater(r['minPinTipGapMm'], 0)
        self.assertGreater(r['minContactStopOverlapMm'], 0)
        self.assertGreater(r['minSpringTravelMm'], 0)

    def test_step_roundtrip(self):
        with tempfile.TemporaryDirectory() as d:
            base, cap, locks = g.build_housing(2, 6)
            for i, shape in enumerate((base, cap, *locks, g.build_contact(.32))):
                g.export_checked(shape, Path(d)/f'{i}.step')


if __name__ == '__main__':
    unittest.main()
