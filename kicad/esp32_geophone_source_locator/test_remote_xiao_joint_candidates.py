import itertools
import random
import tempfile
from pathlib import Path
import unittest
import cadquery as cq
from select_remote_xiao_joint_candidates import Candidate, select_joint


def wire(pin, name, y, length=10., x=0.):
    return Candidate(pin, name, length, cq.Solid.makeCylinder(.35, length, cq.Vector(x,y,0), cq.Vector(1,0,0)))


class JointCandidateTests(unittest.TestCase):
    def test_backtracks_to_non_greedy_candidate(self):
        # Both groups have two candidates; greedily picking 1/short fails.
        pool = [wire(1,'short',0,10), wire(1,'alternate',3,11),
                wire(3,'old',0,12), wire(3,'alternative',.2,13), wire(7,'only',6)]
        r = select_joint(pool,[1,3,7])
        self.assertTrue(r['fullPoolCoverage'])
        self.assertTrue(r['optimalInFinitePool'])
        self.assertEqual([(c.pin,c.name) for c in r['selected']],[(1,'alternate'),(3,'old'),(7,'only')])

    def test_can_replace_installed_route(self):
        pool=[wire(3,'installed',0,10),wire(3,'replacement',3,12),wire(1,'only',0,11)]
        r=select_joint(pool,[1,3])
        self.assertTrue(r['fullPoolCoverage'])
        self.assertEqual(r['selected'][1].name,'replacement')

    def test_against_exhaustive_oracle(self):
        rng=random.Random(771)
        for _ in range(12):
            groups=[[wire(p,str(i),rng.randrange(8)*.4,rng.randrange(8,15)) for i in range(3)] for p in (1,3,7)]
            best=(0,0.)
            for combo in itertools.product(*[[None]+g for g in groups]):
                selected=[c for c in combo if c is not None]
                if all(a.envelope.distance(b.envelope)>=.1 for a,b in itertools.combinations(selected,2)):
                    best=max(best,(len(selected),-sum(c.length_mm for c in selected)))
            r=select_joint(list(itertools.chain.from_iterable(groups)),[1,3,7])
            self.assertTrue(r['optimalInFinitePool'])
            self.assertEqual((len(r['selected']),-r['totalLengthMm']),best)

    def test_pairwise_clique_cannot_be_coinstalled(self):
        r = select_joint([wire(1,'a',0),wire(3,'b',.1),wire(11,'c',.2)],[1,3,11])
        self.assertEqual(len(r['selected']),1)
        self.assertTrue(r['optimalInFinitePool'])
        self.assertFalse(r['fullPoolCoverage'])

    def test_touch_and_insufficient_clearance_rejected(self):
        for offset in (.7,.75):
            r=select_joint([wire(1,'a',0),wire(3,'b',offset)],[1,3])
            self.assertFalse(r['fullPoolCoverage'])
        self.assertTrue(select_joint([wire(1,'a',0),wire(3,'b',.82)],[1,3])['fullPoolCoverage'])

    def test_independent_step_import_identical_rejected(self):
        a=wire(1,'a',0)
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)/'wire.step'
            a.envelope.exportStep(str(p),precision_mode=1)
            b=Candidate(3,'b',10.,cq.importers.importStep(str(p)).val().Solids()[0])
            self.assertFalse(select_joint([a,b],[1,3])['fullPoolCoverage'])

    def test_missing_group_and_capped_search_not_success(self):
        self.assertEqual(select_joint([wire(1,'a',0)],[1,7])['missingPins'],(7,))
        r=select_joint([wire(1,'a',0),wire(3,'b',2)],[1,3],node_limit=1)
        self.assertFalse(r['optimalInFinitePool'])
        self.assertFalse(r['fullPoolCoverage'])

    def test_reject_bad_inputs(self):
        a=wire(1,'a',0)
        for args in (([a,a],[1]),([a],[1,1]),([a],[3])):
            with self.assertRaises(ValueError): select_joint(*args)
        with self.assertRaises(ValueError): select_joint([a],[1],min_gap_mm=0.)
        with self.assertRaises(ValueError): select_joint([Candidate(1,'bad',1.,cq.Vertex.makeVertex(0,0,0))],[1])

    def test_length_tiebreak_and_input_order(self):
        pool=[wire(1,'long',0,12),wire(1,'short',3,10),wire(3,'a',6)]
        for cs in (pool,list(reversed(pool))):
            r=select_joint(cs,[3,1]);self.assertEqual(r['totalLengthMm'],20.)
            self.assertEqual(r['selected'][0].name,'short')


if __name__=='__main__': unittest.main()
