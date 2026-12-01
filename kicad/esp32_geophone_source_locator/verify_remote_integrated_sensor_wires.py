import unittest
from pathlib import Path
import cadquery as cq
import generate_remote_integrated_sensor_wires as m

ROOT=Path(__file__).resolve().parent

class IntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.report,cls.parts=m.integrate(ROOT/'contacts_fixture.json',ROOT/'REMOTE_sensor_bare_core_contacts_candidate.step',ROOT/'REMOTE_BMP280_contact_candidates.step',ROOT/'REMOTE_XIAO_service_revision_candidate.step')

    def test_ten_continuous_copper_bodies(self):
        self.assertEqual(len(self.report['routes']),10)
        self.assertEqual(self.report['qualifiedFullWires'],0)
        self.assertEqual(len(self.parts),26)
        for key,shape in self.parts.items():
            self.assertTrue(shape.isValid())
            self.assertEqual(len(shape.Solids()),1)

    def test_pairwise_clearance(self):
        self.assertEqual(self.report['wirePairChecks'],45)
        self.assertGreaterEqual(self.report['minimumWireGapMm'],.1-1e-6)
        self.assertEqual(self.report['xiaoCandidateChecks'],220)

    def test_wrong_input_fails_closed(self):
        with self.assertRaises(ValueError):m.load_step(ROOT/'REMOTE_BMP280_contact_candidates.step',m.SENSOR_SHA,4)

    def test_displaced_contact_does_not_join(self):
        a=cq.Solid.makeCylinder(.16,1,cq.Vector(0,0,0),cq.Vector(1,0,0))
        b=a.translate((1.1,0,0))
        with self.assertRaises(ValueError):m.join_contact(a,b)

if __name__=='__main__':unittest.main()
