import json
import unittest
import cadquery as cq
from jge_continuous import swept_centerline, family, root, w, bbox_gap, MAX_LIFT

class ContinuousU(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        f=root/'Tools/contacts_fixture.json'
        assert w.git_blob(f)==w.FIXTURE_SHA
        cls.records=[r for r in json.loads(f.read_text())['routes'] if r[0].startswith('JGE1:')]

    def test_exact_centerline_samples_are_covered(self):
        for rec in self.records:
            sets=dict(swept_centerline(rec))
            for h in (0,.01,.25,1.3,3.05,5.7,MAX_LIFT):
                es,_=family(rec,h)
                for i,e in enumerate(es):
                    s=sets[f'leg:{i}' if i in (0,4) else f'bridge:{i}']
                    for f in (0.,.1,.5,.9,1.):
                        v=cq.Vertex.makeVertex(*e.positionAt(f).toTuple())
                        self.assertLess(v.distance(s),1e-7)

    def test_swept_face_finds_intermediate_obstacle(self):
        rec=self.records[0]
        es,_=family(rec,MAX_LIFT/2)
        p=es[2].positionAt(.5)
        obstacle=cq.Solid.makeSphere(.01,p,angleDegrees1=-90)
        self.assertGreater(family(rec,0)[0][2].distance(obstacle),1.)
        self.assertGreater(family(rec,MAX_LIFT)[0][2].distance(obstacle),1.)
        self.assertLess(dict(swept_centerline(rec))['bridge:2'].distance(obstacle),1e-7)

    def test_contained_centerline_distance_is_zero(self):
        obstacle=cq.Solid.makeBox(4,4,4,cq.Vector(-2,-2,-2))
        e=cq.Edge.makeLine(cq.Vector(0,0,0),cq.Vector(1,0,0))
        f=cq.Face.makeFromWires(cq.Wire.makePolygon([cq.Vector(0,0,0),cq.Vector(1,0,0),cq.Vector(1,1,0),cq.Vector(0,1,0),cq.Vector(0,0,0)]))
        self.assertLess(e.distance(obstacle),1e-7)
        self.assertLess(f.distance(obstacle),1e-7)

    def test_bounds(self):
        self.assertAlmostEqual(bbox_gap((0,0,0,1,1,1),(3,4,0,4,5,1)),13**.5)
        self.assertEqual(bbox_gap((0,0,0,1,1,1),(.5,.5,.5,2,2,2)),0)

    def test_reject_unsupported(self):
        rec=json.loads(json.dumps(self.records[0]));rec[-1][1]=2
        with self.assertRaises(ValueError):swept_centerline(rec)

if __name__=='__main__':unittest.main()
