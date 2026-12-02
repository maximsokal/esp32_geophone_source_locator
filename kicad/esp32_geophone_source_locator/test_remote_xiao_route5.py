import math
import unittest

import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_lower_launches as lower
import generate_remote_xiao_route5 as m


class Route5Tests(unittest.TestCase):
    def test_nominal_route_and_contact(self):
        _, source = lower.lower_launch(5)
        sections, tip, length = m.geometry((-22.035, 17.796499999999998, 35.193),
                                          source['end'], source['tangent'])
        self.assertEqual([len(s) for s in sections], [1, 12, 4])
        self.assertAlmostEqual(length, 57.60256059257903, places=6)
        self.assertAlmostEqual(tip.BoundingBox().xmax, -22.035, places=6)
        edges = [e for s in sections for e in s]
        self.assertTrue(all(abs(e.radius()-3.) < 1e-6 for e in edges if e.geomType() == 'CIRCLE'))
        for a, b in zip(edges, edges[1:]):
            self.assertLessEqual((a.positionAt(1)-b.positionAt(0)).Length, w.TOL)
            self.assertLessEqual((a.tangentAt(1)-b.tangentAt(0)).Length, w.TOL)

    def test_exact_source_prefix(self):
        _, source = lower.lower_launch(5)
        sections, _, _ = m.geometry((-22.035, 17.796499999999998, 35.193),
                                    source['end'], source['tangent'])
        self.assertAlmostEqual(sections[0][0].Length(), 3*math.pi/4, places=6)
        self.assertAlmostEqual((sections[0][0].tangentAt(1)-cq.Vector(0,-1,0)).Length, 0., places=6)
        self.assertAlmostEqual((sections[0][0].positionAt(1)-cq.Vector(-23.95,16.57572980384169,11.958370490960977)).Length, 0., places=6)


if __name__ == '__main__':
    unittest.main()
