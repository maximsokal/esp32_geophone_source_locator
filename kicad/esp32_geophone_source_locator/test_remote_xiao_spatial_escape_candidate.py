import math,unittest
import cadquery as cq
import generate_remote_xiao_spatial_escape_candidate as m
import generate_remote_integrated_sensor_wires as w

class SpatialEscapeTests(unittest.TestCase):
    def test_three_bends_are_nonplanar_and_tangent(self):
        a,t,edges,d=m.path((-23.95,18.54,13.85),.1,180,60,-60,0.)
        arcs=[e for e in edges if e.geomType()=='CIRCLE']
        self.assertEqual(len(arcs),3)
        self.assertTrue(all(abs(e.radius()-3)<1e-6 for e in arcs))
        q=arcs[0].tangentAt(1);v=arcs[1].tangentAt(1)
        self.assertGreater(abs(t.dot(q.cross(v))),.1)
        self.assertAlmostEqual((arcs[-1].tangentAt(1)-cq.Vector(0,0,1)).Length,0.,places=6)
        self.assertAlmostEqual(sum(e.Length() for e in edges),11.322873423572375,places=6)
        self.assertAlmostEqual((d-cq.Vector(-21.23567604949415,12.085836543402007,14.291600107906111)).Length,0.,places=6)

    def test_copper_and_jacket_partition(self):
        a,t,e,_=m.path((-23.95,18.54,13.85),.1,180,60,-60,0.)
        env=w.sweep(e,a,t,.35);core=w.sweep(e,a,t,.16);jacket=w.one(env.cut(core))
        self.assertLessEqual(w.common(core,jacket),w.TOL)
        self.assertAlmostEqual(env.Volume(),core.Volume()+jacket.Volume(),places=6)

    def test_invalid_radius_and_reversal_rejected(self):
        with self.assertRaises(ValueError):m.bend([],cq.Vector(0,0,0),cq.Vector(1,0,0),cq.Vector(0,1,0),2.99)
        with self.assertRaises(ValueError):m.bend([],cq.Vector(0,0,0),cq.Vector(1,0,0),cq.Vector(-1,0,0))
        with self.assertRaises(ValueError):m.path((0,0,0),math.nan,180,60,-60,0.)

if __name__=='__main__':unittest.main()
