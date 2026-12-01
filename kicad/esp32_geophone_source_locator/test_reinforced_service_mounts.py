import math
from pathlib import Path
import tempfile
import unittest

import cadquery as cq
import generate_reinforced_service_mounts as g
from generate_service_mounts import overlap, cyl


class ReinforcedServiceMountTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root=Path(__file__).resolve().parent
        cls.tmp=tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.out=Path(cls.tmp.name)/'native'
        cls.report=g.run(cls.root,cls.out)
        cls.groups=[cq.Compound.makeCompound(cq.importers.importStep(str(cls.out/g.MECH/(n+'.step'))).vals()) for n in (g.prior.NAMES[0],)+g.NAMES]

    def test_exact_source_and_native_gate(self):
        self.assertEqual([len(s.Solids()) for s in self.groups],[1,18,18,18,18])
        self.assertEqual(self.report['solidPairs'],2628)
        gate=self.report['cadGate']
        self.assertEqual(gate['validImports'],5)
        self.assertEqual(gate['errors']+gate['positiveVolumeIntersections']+gate['internalPositiveVolumeIntersections'],[])
        self.assertEqual(g.prior.sha(self.out/g.MECH/(g.prior.NAMES[0]+'.step')),g.SOURCE_SHA[0])

    def test_seat_improvement(self):
        self.assertEqual([round(s['areaMm2'],6) for s in self.report['seats']],[.96,.96])
        self.assertGreater(self.report['nominalD7DielectricMm'],.4285)
        self.assertGreater(self.report['nominalD7MetalMm'],.965)

    def test_solder_broad_phase_and_native_pairs(self):
        s=self.report['solder']
        self.assertEqual(len(s['candidateChecks']),24)
        self.assertTrue(all(v['commonMm3']<=g.TOL for v in s['candidateChecks']))
        self.assertAlmostEqual(s['bodyLowerBoundMm'],.107,places=6)
        self.assertAlmostEqual(s['metalLowerBoundMm'],1.015,places=6)
        self.assertAlmostEqual(s['bodyResidualMm'],.007,places=6)

    def test_tolerance_corners(self):
        t=self.report['tolerance'];r=t['ranges']
        self.assertEqual(t['corners'],1024)
        for n,expected in [('tipClearanceMm',[.15,.65]),('effectiveEngagementMm',[1.1,1.5]),('sideBarrierMm',[.6,.7]),('backBarrierMm',[.4,.6]),('insertDepthFitMm',[.075,.225]),('insertWidthFitMm',[.075,.225])]:
            self.assertEqual([round(v,6) for v in r[n]],expected)

    def test_tolerance_fail_closed(self):
        self.assertEqual(g.tolerance_stack({'washer':(0,0)})['status'],'blocked_tolerance_stack')
        self.assertEqual(g.tolerance_stack({'pocket_width':(2.8,2.9)})['status'],'blocked_tolerance_stack')
        with self.assertRaises(ValueError):g.tolerance_stack({'washer':(.55,.45)})

    def test_washer_and_recess_geometry(self):
        screws=self.groups[3].Solids();washers=self.groups[4].Solids()
        for (n,a,s,u,z,_),screw,washer in zip(g.prior.mounts(),screws,washers):
            wall=27 if a=='x' else 40
            recess=g.prior.hex_socket(a,s,u,z,wall+.5)
            self.assertLessEqual(overlap(screw,recess),g.TOL)
            self.assertAlmostEqual(washer.Volume(),math.pi*(2**2-1.1**2)*.5,places=6)
            self.assertLessEqual(overlap(washer,cyl(1.1,.5,a,s,u,z,wall+.5)),g.TOL)

    def test_selected_motion(self):
        r=self.report
        self.assertEqual(r['staticHits']+r['toolHits']+r['motionHits'],[])
        self.assertEqual([r[k] for k in ('toolCorridors','bracketSweeps','moduleSweeps','screwWasherSweeps')],[18,18,4,18])
        self.assertEqual(r['bareBoardSweepOverlapMm3'],0)

    def test_release_remains_blocked(self):
        self.assertEqual(self.report['status'],'candidate_release_blocked')


if __name__=='__main__':unittest.main()
