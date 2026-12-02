import math,unittest
import cadquery as cq
import generate_remote_xiao_upturn_candidates as m
import generate_remote_integrated_sensor_wires as w

class UpturnTests(unittest.TestCase):
    def test_selected_paths_are_tangent_with_three_mm_bends(self):
        for pin,(lead,phi) in m.SELECTED.items():
            start=(-23.95,16+2.54*(pin//2),13.85);a,t,edges,d=m.upturn(start,lead,phi)
            self.assertEqual(len(edges),3)
            self.assertEqual(edges[0].tangentAt(0).toTuple(),(0.,0.,-1.))
            self.assertAlmostEqual((edges[-1].tangentAt(1)-cq.Vector(0,0,1)).Length,0.,places=6)
            self.assertAlmostEqual(sum(e.Length() for e in edges),lead+3*math.pi,places=6)
            self.assertTrue(all(abs(e.radius()-3.)<1e-6 for e in edges[1:]))
            for a,b in zip(edges,edges[1:]):self.assertAlmostEqual((a.tangentAt(1)-b.tangentAt(0)).Length,0.,places=6)
    def test_three_mm_upturn_preserves_core_and_jacket(self):
        a,t,edges,d=m.upturn((-23.95,21.08,13.85),.1,0)
        env=w.sweep(edges,a,t,.35);core=w.sweep(edges,a,t,.16);jacket=w.one(env.cut(core))
        self.assertLessEqual(w.common(core,jacket),w.TOL)
        self.assertAlmostEqual(env.Volume(),core.Volume()+jacket.Volume(),places=6)
    def test_invalid_lead_rejected(self):
        for lead in (-1.,0.,5.,math.nan):
            with self.assertRaises(ValueError):m.upturn((-23.95,16,13.85),lead,0)

if __name__=='__main__':unittest.main()
