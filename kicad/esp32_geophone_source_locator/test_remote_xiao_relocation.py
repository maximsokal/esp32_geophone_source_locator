import itertools,json,math,unittest
from pathlib import Path
import cadquery as cq
import generate_remote_xiao_relocation as m
import generate_remote_wire_routes as launch
import generate_remote_integrated_sensor_wires as w
import verify_remote_xiao_angled_targets as t

ROOT=Path(__file__).resolve().parent

class RelocationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        report=m.pinned(ROOT/'remote_stage_5_5_17_4_5_report.json','386bfef4452a4552ae822d7e8f41e0de76b1b954')
        cls.records={r['key'][1]:r for r in report['routes'] if r['key'][0]=='JX1'}
        cls.parts=m.clamp(cls.records)
    def test_shortening_does_not_move_bends(self):
        for pin in m.ODD:
            old=self.records[pin];new=m.shortened(old)
            self.assertEqual(new['end'][1],11.1)
            self.assertAlmostEqual(new['lengthMm']-old['lengthMm'],.4)
            for key in ('start','arcStart','arcMid','arcEnd','radius'):
                self.assertEqual(old[key],new[key])
    def test_nominal_clamp_and_curved_channels(self):
        self.assertEqual(len(self.parts),6)
        for s in self.parts.values():self.assertTrue(s.isValid())
        for a,b in itertools.combinations(self.parts.values(),2):self.assertLessEqual(w.common(a,b),w.TOL)
        for pin in m.ODD:
            wire=launch.route_shape(m.shortened(self.records[pin]))
            for part in self.parts.values():self.assertLessEqual(w.common(wire,part),w.TOL)
    def test_angled_target_contact_geometry(self):
        p=(-22.035,25.4165,35.193);outer,tip,start,tangent,length=t.target(p,1)
        self.assertTrue(outer.isValid() and tip.isValid())
        self.assertEqual(tangent,(0.,0.,1.))
        self.assertAlmostEqual(tip.BoundingBox().xmax,p[0],places=6)
        self.assertAlmostEqual(length,4.196948749501527,places=6)
        pad=cq.Solid.makeCylinder(.5,.035,cq.Vector(*p),cq.Vector(1,0,0));joined=w.join_contact(pad,tip)
        self.assertAlmostEqual((pad.Area()+tip.Area()-joined.Area())/2,math.pi*.16**2/.5,places=6)
    def test_full_candidate_has_connected_core(self):
        outer,core,jacket,tip,length=m.angled_path((-22.035,25.4165,35.193))
        self.assertEqual(len(core.Solids()),1);self.assertEqual(len(jacket.Solids()),1)
        self.assertAlmostEqual(length,50.6547026606585,places=6)
        self.assertLessEqual(w.common(core,jacket),w.TOL)
    def test_face_gap_for_overlapping_aabbs(self):
        a=cq.Solid.makeCylinder(1,1)
        b=a.translate((1.5,1.5,0))
        self.assertAlmostEqual(w.bbox_gap(a,b),0.)
        self.assertGreaterEqual(t.separated_gap(a,b),.1)
        self.assertLessEqual(t.separated_gap(a,b),a.distance(b)+1e-6)
    def test_containment_is_not_clearance(self):
        a=cq.Solid.makeBox(4,4,4)
        b=cq.Solid.makeBox(1,1,1,cq.Vector(1,1,1))
        self.assertEqual(t.separated_gap(a,b),0.)
    def test_corrected_aux_ground_corridor(self):
        point=(-22.035,26.0888,25.596)
        outer,tip,start,tangent,length=t.target(point,-1,-24.1)
        self.assertEqual(start[0],-24.1)
        self.assertEqual(tangent,(0.,0.,-1.))
        self.assertAlmostEqual(length,5.396948749501532,places=6)
        self.assertAlmostEqual(tip.BoundingBox().xmax,point[0],places=6)
        self.assertTrue(outer.isValid())
    def test_bad_groove_and_wrong_target_rejected(self):
        with self.assertRaises(ValueError):m.clamp(self.records,.2)
        with self.assertRaises(ValueError):t.target((-23.45,25.4165,35.193),1)
if __name__=='__main__':unittest.main()
