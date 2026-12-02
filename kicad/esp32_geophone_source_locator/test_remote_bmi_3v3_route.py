import copy
import json
import math
import unittest
from pathlib import Path

import generate_remote_integrated_sensor_wires as w
import generate_remote_sensor_approaches as g

ROOT=Path(__file__).resolve().parent
FIXTURE=ROOT/'remote_bmi_3v3_route_candidate.json'


def record(data):
    pad=g.endpoint_contract()['modules'][0]['pads'][0]
    prior=json.loads((ROOT/'remote_stage_5_5_17_4_5_report.json').read_text())['routes']
    start=next(r['start'] for r in prior if r['key']==['JG1',1])
    end=[pad['world'][0]-.5,*pad['world'][1:]]
    if (data['id'],data['pin'],data['start'],data['end'])!=('JG1:1','3V3',start,end):raise ValueError('Endpoint identity drift')
    segments=[[s[k] for k in ('kind','a','b','d0','d1')] for s in data['segments']]
    return [data['id'],'grid',start,end,pad['world'],pad['pin'],pad['modelGroup'],segments]


class BMI3V3RouteTests(unittest.TestCase):
    def setUp(self):
        self.data=json.loads(FIXTURE.read_text())

    def test_exact_fixture_and_endpoint_contract(self):
        self.assertEqual(w.git_blob(FIXTURE),'50687fe1a0d7bdeeebbb4f5f88b33e57ec86a5cc')
        rec=record(self.data)
        self.assertEqual(rec[2],[18.35,16.,15.35])
        self.assertEqual(rec[4],[18.32,27.08,19.5])

    def test_native_path_length_tangents_and_radius(self):
        rec=record(self.data);edges,t=w.path_edges(rec)
        self.assertEqual(len(edges),20)
        arcs=[e for e in edges if e.geomType()=='CIRCLE']
        self.assertEqual(len(arcs),10)
        self.assertTrue(all(abs(e.radius()-3.)<1e-6 for e in arcs))
        self.assertAlmostEqual(sum(e.Length() for e in edges),self.data['lengthMm'],places=6)
        self.assertAlmostEqual((edges[-1].positionAt(1)-g.vec(rec[4])).Length,.5,places=6)
        self.assertAlmostEqual((t-g.vec((-1,0,0))).Length,0.,places=6)
        self.assertAlmostEqual((edges[-1].tangentAt(1)-g.vec((1,0,0))).Length,0.,places=6)

    def test_rejects_endpoint_drift(self):
        self.data['end'][1]+=.1
        with self.assertRaises(ValueError):record(self.data)

    def test_rejects_discontinuous_segment(self):
        self.data['segments'][2]['a'][1]+=.1
        with self.assertRaises(ValueError):w.path_edges(record(self.data))

    def test_rejects_wrong_arc_direction(self):
        self.data['segments'][1]['d1']=4
        with self.assertRaises(ValueError):w.path_edges(record(self.data))

if __name__=='__main__':unittest.main()
