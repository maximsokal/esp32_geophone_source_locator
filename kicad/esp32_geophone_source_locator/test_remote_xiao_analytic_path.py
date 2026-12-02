import math
import unittest

import cadquery as cq
import generate_remote_integrated_sensor_wires as w
import generate_remote_xiao_spatial_escape_candidate as spatial
import recover_remote_xiao_analytic_path as m


class AnalyticPathTests(unittest.TestCase):
    def setUp(self):
        self.a = cq.Vector(0,0,0)
        self.t = cq.Vector(1,0,0)
        self.edges = [cq.Edge.makeLine(self.a,cq.Vector(2,0,0))]
        b = spatial.bend(self.edges,cq.Vector(2,0,0),self.t,cq.Vector(0,1,0))
        self.goal = b+cq.Vector(0,2,0)
        self.edges.append(cq.Edge.makeLine(b,self.goal))
        self.core = w.sweep(self.edges,self.a,self.t,.16)

    def test_analytic_recovery(self):
        result = m.recover(self.core,self.a,self.t,self.goal,cq.Vector(0,1,0))
        self.assertEqual(len(result),3)
        self.assertAlmostEqual(sum(e.Length() for e in result),4+1.5*math.pi,places=6)
        self.assertAlmostEqual(result[1].radius(),3.,places=6)
        for a,b in zip(result,result[1:]):
            self.assertLessEqual((a.positionAt(1)-b.positionAt(0)).Length,w.TOL)
            self.assertLessEqual((a.tangentAt(1)-b.tangentAt(0)).Length,w.TOL)

    def test_wrong_source_fails(self):
        with self.assertRaises(ValueError):
            m.recover(self.core,cq.Vector(0,1,0),self.t,self.goal,cq.Vector(0,1,0))

    def test_wrong_terminal_tangent_fails(self):
        with self.assertRaises(ValueError):
            m.recover(self.core,self.a,self.t,self.goal,cq.Vector(1,0,0))

    def test_wrong_core_radius_fails(self):
        with self.assertRaises(ValueError):
            m.recover(w.sweep(self.edges,self.a,self.t,.17),self.a,self.t,self.goal,cq.Vector(0,1,0))


if __name__ == '__main__':
    unittest.main()
