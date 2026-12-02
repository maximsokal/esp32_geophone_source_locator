import itertools
import unittest

import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_lower_launches as m
import generate_remote_xiao_staggered_launches as st


class LowerLaunchTests(unittest.TestCase):
    def test_two_mm_lower_exit(self):
        for pin, sign in ((5, -1), (9, 1)):
            parts, r = m.lower_launch(pin)
            d = cq.Vector(*r['end']) - cq.Vector(*r['start'])
            self.assertAlmostEqual(d.Length, 2., places=6)
            self.assertAlmostEqual(d.z, -2**.5, places=6)
            self.assertGreater(sign*d.y, 0.)
            self.assertAlmostEqual(r['end'][2], 12.837050147401335, places=6)
            self.assertTrue(all(s.isValid() and len(s.Solids()) == 1 for s in parts.values()))
            self.assertTrue(all(w.common(a, b) <= w.TOL for a, b in itertools.combinations(parts.values(), 2)))

    def test_pair_clearance(self):
        a, _ = m.lower_launch(5)
        b, _ = m.lower_launch(9)
        self.assertGreaterEqual(st.pair(a, b), .1-w.TOL)

    def test_unselected_pin_rejected(self):
        with self.assertRaises(ValueError):
            m.lower_launch(3)


if __name__ == '__main__':
    unittest.main()
