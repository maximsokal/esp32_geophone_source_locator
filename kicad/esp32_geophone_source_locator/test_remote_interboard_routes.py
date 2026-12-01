import copy
import json
import unittest
from pathlib import Path
import generate_remote_interboard_routes as g
import build_remote_endpoint_contract as e

ROOT=Path(__file__).resolve().parent

class InterboardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.contract=json.loads((ROOT/'remote_interboard_route_contract.json').read_text())
        cls.previous=json.loads((ROOT/'remote_stage_5_5_17_4_5_report.json').read_text())
    def test_source_hashes(self):
        self.assertEqual(len(g.verify_sources(ROOT)),6)
    def test_route_endpoint_discontinuity(self):
        r=copy.deepcopy(self.contract['routes'][0]);r['segments'][0]['a'][0]+=.1
        with self.assertRaises(ValueError):g.build_route(r)
    def test_invalid_radius_geometry(self):
        r=copy.deepcopy(self.contract['routes'][0]);s=next(s for s in r['segments'] if s['kind']=='arc');s['b'][0]+=.1
        with self.assertRaises(ValueError):g.build_route(r)
    def test_wrong_pin_identity(self):
        r=copy.deepcopy(self.contract['routes'][0]);r['pin']=2
        with self.assertRaises(ValueError):g.build_route(r)
    def test_wrong_tangent(self):
        r=copy.deepcopy(self.contract['routes'][0]);r['segments'][0]['d0']=0
        with self.assertRaises(ValueError):g.build_route(r)
    def test_full_native_screen(self):
        routes,report=g.validate(self.contract,self.previous)
        self.assertEqual(len(routes),5);self.assertEqual(report['pairChecks'],10)
        self.assertEqual(len(report['materialInterfaces']),20);self.assertEqual(report['preservedInitialSegments'],26)
        self.assertGreater(report['minimumPairGapMm'],.4);self.assertFalse(report['staticHits'])
        self.assertAlmostEqual(sum(r['lengthMm'] for r in routes),283.82033717615695,places=6)
        self.assertEqual(sum(r['arcs'] for r in routes),42)
    def test_endpoint_wire_mapping(self):
        c=e.build();self.assertEqual(c['physicalWires'],31);self.assertEqual(c['socketEndings'],36)
        self.assertEqual(len({x['id'] for x in c['wires']}),31)
        self.assertEqual(len([w for w in c['wires'] if w['destination']['candidateRouteReady']]),5)
        self.assertEqual(c,json.loads((ROOT/'remote_endpoint_contract_candidate.json').read_text()))
    def test_auxiliary_fail_closed(self):
        w={x['id']:x['destination'] for x in e.build()['wires']}
        self.assertEqual(w['JX1:10']['seriesLink'],'R16');self.assertEqual(w['JX1:11']['seriesLink'],'R17')
        for k in ('JX1:10','JX1:11'):
            self.assertEqual(w[k]['seriesLinkAttr'],'smd dnp');self.assertFalse(w[k]['candidateRouteReady'])
        self.assertEqual(w['JX1:12']['sourceNet'],'GND')
    def test_provisional_sensor_coordinates_not_world(self):
        for w in e.build()['wires']:
            d=w['destination']
            if d['ref'] in ('U18','U120','GEO1'):
                self.assertIsNone(d['nominalWorldCenterMm']);self.assertFalse(d['candidateRouteReady'])

if __name__=='__main__':unittest.main()
