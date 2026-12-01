import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from verify_remote_service_mounts_release import audit, load, NEW


class ServiceMountReleaseTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = Path(os.environ.get('REMOTE_SERVICE_ROOT', Path(__file__).resolve().parent)).resolve()
        cls.result = audit(cls.root)

    def test_native_imports(self):
        self.assertEqual(list(self.result['nativeImports'].values()), [1, 18, 18])

    def test_tool_and_head(self):
        self.assertEqual(len(self.result['driver']), 18)
        for row in self.result['driver']:
            self.assertFalse(row['toolHits'])
            self.assertFalse(row['headHits'])
        self.assertGreater(min(row['minHeadToOtherNewHeadMm'] for row in self.result['driver']), 1)

    def test_thread_envelope_is_not_manufacturing_geometry(self):
        self.assertEqual(len(self.result['thread']), 18)
        for row in self.result['thread']:
            self.assertAlmostEqual(row['shaftInBracketMm3'], 0)
            self.assertAlmostEqual(row['boreVoidMm3'], row['boreVolumeMm3'])
            self.assertAlmostEqual(row['missingPretapAnnulusMm3'], 2.7143360527)
            self.assertEqual(row['turnsNominal'], 5)

    def test_castellated_contact_blocks_release(self):
        pad = self.result['padCounterexample']
        self.assertEqual(pad['ref'], 'U9.8')
        self.assertGreater(pad['unclippedAnnulusCommonMm3'], .01)
        self.assertAlmostEqual(pad['clippedAnnulusCommonMm3'], 0)
        self.assertAlmostEqual(pad['clippedAnnulusDistanceMm'], 0)
        self.assertAlmostEqual(pad['screwDistanceMm'], .965)
        self.assertTrue(self.result['status'].startswith('blocked'))

    def test_missing_source_fails_closed(self):
        with tempfile.TemporaryDirectory() as tmp, self.assertRaises(OSError):
            load(Path(tmp), NEW[0], 1)

    def test_cli_nonzero(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'report.json'
            p = subprocess.run([sys.executable, str(Path(__file__).with_name('verify_remote_service_mounts_release.py')), '--root', str(self.root), '--out', str(out)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 2, p.stderr)
            self.assertIn('blocked_electrical_isolation_and_thread_specification', out.read_text())


if __name__ == '__main__':
    unittest.main()
