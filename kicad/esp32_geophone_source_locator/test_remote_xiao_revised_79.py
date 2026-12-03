import math
import unittest
import generate_remote_xiao_revised_79 as revised
import generate_remote_xiao_staggered_launches as st
import generate_remote_integrated_sensor_wires as w


class RevisedLaunchTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.groups = {pin: revised.make(pin) for pin in (7, 9)}

    def test_opposed_endpoints_and_radius(self):
        for pin, (_, rec) in self.groups.items():
            self.assertEqual(rec['direction'], (0., -1. if pin == 7 else 1., 0.))
            self.assertAlmostEqual(rec['radiusMm'], 3., places=6)
            self.assertAlmostEqual(rec['lengthMm'], 3*math.pi*(.75 if pin == 7 else .25)+.4, places=6)

    def test_material_groups_and_pair(self):
        for parts, _ in self.groups.values():
            self.assertEqual(set(parts), {'metal', 'copper', 'insulation', 'boot'})
            self.assertTrue(all(s.isValid() and len(s.Solids()) == 1 for s in parts.values()))
        self.assertGreaterEqual(st.pair(self.groups[7][0], self.groups[9][0]), .1-w.TOL)

    def test_reject_unexpected_pin(self):
        with self.assertRaises(ValueError):
            revised.make(5)


if __name__ == '__main__':
    unittest.main()
