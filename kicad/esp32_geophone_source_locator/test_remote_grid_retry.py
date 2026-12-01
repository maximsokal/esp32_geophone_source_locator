import tempfile
import unittest
from pathlib import Path
import numpy as np
import cadquery as cq
import generate_remote_sensor_approaches as g
import search_remote_sensor_grid as grid


class GridRetryTests(unittest.TestCase):
    start=(0,0,10)
    end=(12,12,10)
    region=(-1,-1,9,14,14,11)
    wires=np.empty((0,3))

    def solve(self,items):
        self.assertTrue(hasattr(grid,'find_native_candidate'),'Native retry is missing')
        return grid.find_native_candidate(self.start,self.end,0,2,self.region,items,self.wires,g.cached(items))

    def test_unobstructed_uses_first_search(self):
        candidate,attempts=self.solve([])
        self.assertIsNotNone(candidate)
        self.assertEqual([a['status'] for a in attempts],['accepted'])
        self.assertTrue(candidate['shape'].isValid())

    def test_native_rejection_retries_with_real_obstacle(self):
        obstacle=g.box((7.3,5.8,9.5,7.7,6.2,10.5))
        items=[('REMOTE_JL1_JL2_test_obstacle',obstacle)]
        raw,_=grid.search(self.start,self.end,0,2,self.region,items,self.wires)
        (original,_),_=grid.build_segments(raw,self.start,grid.DIRS[0])
        self.assertGreater(g.common(original,obstacle),g.TOL)
        candidate,attempts=self.solve(items)
        self.assertIsNotNone(candidate)
        self.assertEqual(attempts[0]['status'],'native_collision')
        self.assertEqual(attempts[-1]['status'],'accepted')
        self.assertEqual(g.first_hit(candidate['shape'],g.cached(items)),None)
        self.assertTrue(all(abs(e.radius()-3.)<1e-6 for e in candidate['edges'] if e.geomType()=='CIRCLE'))
        self.assertAlmostEqual(candidate['copper'].Volume()+candidate['insulation'].Volume(),candidate['shape'].Volume(),places=5)

    def test_half_mm_lattice_finds_narrow_passage(self):
        items=[('left',g.box((-1,.95,9,2.1,1.05,11))),('right',g.box((3.4,.95,9,14,1.05,11)))]
        candidate,attempts=self.solve(items)
        self.assertIsNotNone(candidate)
        self.assertEqual([(a['latticeStepMm'],a['status']) for a in attempts],[(1.,'no_route'),(.5,'accepted')])
        self.assertEqual(candidate['segments'][0]['b'],[.5,0.,10.])
        self.assertIsNone(g.first_hit(candidate['shape'],g.cached(items)))
        with tempfile.TemporaryDirectory() as tmp:
            for material in ('copper','insulation'):
                shape=candidate[material];path=Path(tmp)/(material+'.step')
                cq.exporters.export(shape,str(path))
                restored=cq.importers.importStep(str(path)).val()
                self.assertTrue(restored.isValid())
                self.assertEqual(len(restored.Solids()),1)
                self.assertAlmostEqual(restored.Volume(),shape.Volume(),places=5)

    def test_impossible_route_stays_blocked(self):
        obstacle=g.box((.1,-1,9,1.5,14,11))
        candidate,attempts=self.solve([('wall',obstacle)])
        self.assertIsNone(candidate)
        self.assertEqual([a['status'] for a in attempts],['no_route','no_route'])


if __name__=='__main__':unittest.main()
