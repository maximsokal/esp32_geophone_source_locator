import copy
import json
import math
import os
from pathlib import Path
import tempfile
import unittest

import cadquery as cq
import generate_insulated_service_mounts as g
from generate_service_mounts import cyl, overlap


class InsulatedMountTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = Path(__file__).resolve().parent
        cls.base = Path(os.environ.get('REMOTE_SERVICE_ALTERNATE_STEP', cls.root/g.MECH/'REMOTE_case_service_alternate_candidate.step'))
        cls.fixture = json.loads((cls.root/'remote_insulated_copper_fixture.json').read_text())
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.out = Path(cls.temp.name)/'native'
        cls.r = g.run(cls.base, cls.out, cls.fixture)
        cls.groups = [cq.Compound.makeCompound(cq.importers.importStep(str(cls.out/g.MECH/(n+'.step'))).vals()) for n in g.NAMES]
        cls.parts = [dict(zip([m[0] for m in g.mounts()], s.Solids())) for s in cls.groups[1:]]

    def test_groups_and_native_gate(self):
        self.assertEqual([len(s.Solids()) for s in self.groups], [1,18,18,18])
        self.assertEqual(self.r['cadGate']['validImports'], 4)
        self.assertEqual(self.r['cadGate']['positiveVolumeIntersections'], [])
        self.assertEqual(self.r['cadGate']['internalPositiveVolumeIntersections'], [])
        self.assertEqual(self.r['pairCount'], 1485)

    def test_d7_contact_and_seating(self):
        c = self.r['contacts']
        self.assertAlmostEqual(c['D7_RX_dielectricDistanceMm'], .4285, places=6)
        self.assertAlmostEqual(c['D7_RX_metalDistanceMm'], .965, places=6)
        self.assertEqual([round(x['nominalSeatAreaMm2'], 6) for x in c['lowerSeatContact']], [.17,.16])

    def test_moved_wall_hole(self):
        case = self.groups[0]
        old = cyl(1.1,2,'x',-1,31.2,19,27)
        new = cyl(1.1,2,'x',-1,26.28,19,27)
        self.assertAlmostEqual(overlap(old, case), old.Volume(), places=6)
        self.assertLessEqual(overlap(new, case), g.TOL)

    def test_captive_insert_and_barrier(self):
        brackets, inserts, _ = self.parts
        for n,a,s,u,z,_ in g.mounts():
            inner = (27 if a=='x' else 40)-2
            pocket = g.block(a,s,u,z,inner,2.1,3.1)
            rear = g.block(a,s,u,z,inner-2.1,.3,3.1)
            self.assertAlmostEqual(overlap(pocket,brackets[n]),0,places=6)
            self.assertAlmostEqual(overlap(rear,brackets[n]),rear.Volume(),places=6)
            self.assertAlmostEqual(inserts[n].Volume(),18-2*math.pi,places=6)

    def test_hex_recess(self):
        screws = self.parts[2]
        for n,a,s,u,z,_ in g.mounts():
            wall=27 if a=='x' else 40
            socket=g.hex_socket(a,s,u,z,wall)
            self.assertLessEqual(overlap(screws[n],socket),g.TOL)
            self.assertAlmostEqual(screws[n].Volume(),4*math.pi+2*math.pi*1.9**2-socket.Volume(),places=6)

    def test_motion(self):
        self.assertEqual(self.r['driverHits'],[])
        self.assertEqual(self.r['screwMotionHits'],[])
        self.assertEqual(self.r['baselineMotion']['bareBoardSweepAfterRemovalMm3'],0)
        self.assertTrue(all(not x['hits'] for x in self.r['baselineMotion']['moduleMotion']+self.r['baselineMotion']['bracketMotion']))

    def test_evidence_fail_closed(self):
        fixture=copy.deepcopy(self.fixture)
        fixture['summary'][2]['metalEnvelopeMinMm']=0
        with self.assertRaises(ValueError):g.check_contacts(list(self.parts[0].items()),list(self.parts[1].items()),list(self.parts[2].items()),fixture)
        fixture=copy.deepcopy(self.fixture);fixture['summary'].pop()
        with self.assertRaises(ValueError):g.check_contacts(list(self.parts[0].items()),list(self.parts[1].items()),list(self.parts[2].items()),fixture)

    def test_release_stays_blocked(self):
        self.assertEqual(self.r['status'],'candidate_release_blocked')


if __name__=='__main__':unittest.main()
