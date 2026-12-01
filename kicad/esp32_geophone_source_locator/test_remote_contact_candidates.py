import json
import math
import unittest
from pathlib import Path
import cadquery as cq
import generate_remote_sensor_contacts as contacts

FIXTURE=Path(__file__).with_name('contacts_fixture.json')

class ContactTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data=json.loads(FIXTURE.read_text())
    def test_four_actual_endpoint_candidates(self):
        report,shapes=contacts.evaluate(self.data['routes'],self.data['faces'])
        self.assertEqual(set(shapes),{'JG1:2','JG1:3','JGE1:1','JGE1:2'})
        self.assertEqual(report['fullComponentWiresVerified'],0)
        self.assertEqual(len(report['blocked']),6)
        for r in report['contacts']:
            self.assertAlmostEqual(r['contactAreaMm2'],math.pi*.16**2,places=6)
            self.assertGreaterEqual(r['minimumOtherRouteGapMm'],.1)
            self.assertIn(round(r['extensionMm'],1),(.5,.8))
    def test_misaligned_tip_rejected(self):
        data=json.loads(FIXTURE.read_text());data['routes'][6][3][1]+=1
        with self.assertRaises(ValueError):contacts.evaluate(data['routes'],data['faces'])
    def test_missing_pad_rejected(self):
        data=json.loads(FIXTURE.read_text());del data['faces']['terminal_positive']
        with self.assertRaises(ValueError):contacts.evaluate(data['routes'],data['faces'])
    def test_obstacle_rejection(self):
        obstacle=cq.Solid.makeBox(.2,.2,.2,cq.Vector(17.9,24.44,19.4))
        report,shapes=contacts.evaluate(self.data['routes'],self.data['faces'],[('injected',obstacle)])
        self.assertNotIn('JG1:2',shapes)
        self.assertIn('JG1:3',shapes)
        self.assertIn('injected',next(r['reason'] for r in report['blocked'] if r['id']=='JG1:2'))
