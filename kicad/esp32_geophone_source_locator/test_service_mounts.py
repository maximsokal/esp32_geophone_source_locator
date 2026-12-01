import copy
import os
from pathlib import Path
import tempfile
import unittest

from generate_service_mounts import BASE, CASE_OLD, LOOSE_OLD, MOUNTS, NEW, check_report, preview, run
from verify_remote_cad import audit


class ServiceMountTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        base = Path(os.environ.get('REMOTE_SERVICE_ALTERNATE_STEP', Path(__file__).resolve().parent / BASE))
        cls.out = Path(cls.temp.name) / 'native'
        cls.r = run(base, cls.out, audit)

    def test_mount_population(self):
        self.assertEqual(len(MOUNTS), 18)
        self.assertEqual(len({m[0] for m in MOUNTS}), 18)
        self.assertEqual(sum('upper' in m[0] for m in MOUNTS), 8)
        self.assertEqual(sum('lower' in m[0] for m in MOUNTS), 8)
        self.assertEqual(sum('rear' in m[0] for m in MOUNTS), 2)

    def test_holes_and_engagement(self):
        for m in self.r['mounts']:
            self.assertAlmostEqual(m['wallHoleCommonMm3'], m['expectedWallHoleMm3'], places=6)
            self.assertEqual(m['engagementMm'], 2)
        self.assertAlmostEqual(self.r['caseVolumeMm3'], 29511.372108, places=5)

    def test_static(self):
        self.assertEqual(self.r['hits'], [])
        self.assertEqual(self.r['cableHits'], [])

    def test_motion(self):
        self.assertEqual(len(self.r['moduleMotion']), 4)
        self.assertEqual(len(self.r['bracketMotion']), 18)
        self.assertEqual(len(self.r['screwMotion']), 18)
        self.assertEqual(self.r['bareBoardSweepAfterRemovalMm3'], 0)
        check_report(self.r)

    def test_native_gate(self):
        self.assertEqual(self.r['nativeCADGate']['validImports'], 3)
        self.assertEqual(self.r['nativeCADGate']['status'], 'native_geometry_screen_pass_not_release')
        for name, count in zip(NEW, [1, 18, 18]):
            self.assertTrue(self.r[name + 'Roundtrip']['valid'])
            self.assertEqual(self.r[name + 'Roundtrip']['solids'], count)

    def test_fail_closed(self):
        for key, value in [('hits', [['a', 'b', 1]]), ('bareBoardSweepAfterRemovalMm3', 1), ('cableHits', [['a', 0, 1]])]:
            changed = copy.deepcopy(self.r)
            changed[key] = value
            with self.assertRaises(ValueError):
                check_report(changed)
        changed = copy.deepcopy(self.r)
        changed['mounts'][0]['wallHoleCommonMm3'] = 0
        with self.assertRaises(ValueError):
            check_report(changed)

    def fixture(self):
        return ''.join(f' (footprint "{name}" (uuid "a1b73c16-4e68-4ed2-9aa1-{i:012d}") (model "${{KIPRJMOD}}/3dmodels/mechanical/{name}.step"))\n' for i, name in enumerate([CASE_OLD, LOOSE_OLD, 'other']))

    def test_preview(self):
        result, paths = preview(self.fixture(), 1, 3)
        self.assertEqual(len(paths), 4)
        self.assertNotIn(CASE_OLD, result)
        self.assertNotIn(LOOSE_OLD, result)
        self.assertTrue(all(any(name in path for path in paths) for name in NEW))

    def test_preview_rejects_drift(self):
        with self.assertRaises(ValueError):
            preview(self.fixture(), 2, 3)
        with self.assertRaises(ValueError):
            preview(self.fixture().replace(' (footprint', ' (other'), 1, 3)


if __name__ == '__main__':
    unittest.main()
