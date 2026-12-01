import os
import tempfile
import unittest
from pathlib import Path

from verify_remote_main_service import BOARD, board_sweep, compare, equal_geometry, load_step


class RemoteMainServiceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = Path(os.environ.get('REMOTE_SERVICE_TEST_ROOT', Path(__file__).resolve().parent)).resolve()
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.export = Path(cls.temp.name) / 'alternate.step'
        cls.result = compare(cls.root, cls.export)

    def test_current_case_blocks_vertical_service(self):
        self.assertEqual(self.result['status'], 'blocked')
        self.assertAlmostEqual(self.result['currentSweepOverlapMm3'], 40.1, places=6)
        hits = self.result['upperSeatHits']
        self.assertEqual(len(hits), 8)
        self.assertTrue(all(hit['volumeMm3'] > 0 for hit in hits))
        self.assertAlmostEqual(sum(hit['volumeMm3'] for hit in hits), 40.1, places=6)

    def test_integrating_bridges_worsens_service(self):
        self.assertAlmostEqual(self.result['sixMoreFixedSweepOverlapMm3'], 49.2, places=6)
        self.assertEqual(sorted(round(hit['volumeMm3'], 6) for hit in self.result['bridgeHits']), [4.5, 4.6])

    def test_four_end_stops_do_not_block_bare_board(self):
        hits = self.result['endStopHits']
        self.assertEqual(len(hits), 4)
        self.assertTrue(all(hit['volumeMm3'] < 1e-6 for hit in hits))

    def test_rear_posts_not_attached_to_current_case(self):
        distances = self.result['rearPostDistancesMm']
        self.assertEqual(len(distances), 2)
        for post in distances:
            self.assertAlmostEqual(post['distanceMm'], 4, places=6)

    def test_alternate_native_step(self):
        self.assertEqual(self.result['alternateSolidCount'], 1)
        self.assertAlmostEqual(self.result['alternateVolumeMm3'], 29648.219884, places=6)
        self.assertLessEqual(self.result['alternateSweepOverlapMm3'], 1e-6)
        self.assertLessEqual(self.result['alternateRoundtripSweepOverlapMm3'], 1e-6)
        self.assertEqual(self.result['alternateStepGate']['status'], 'native_geometry_screen_pass_not_release')

    def test_published_alternate_equivalent_to_native_export(self):
        published = self.root / '3dmodels/mechanical/REMOTE_case_service_alternate_candidate.step'
        equal_geometry(load_step(published), load_step(self.export))

    def test_changed_board_outline_requires_review(self):
        text = (self.root / BOARD).read_text(encoding='utf-8')
        with self.assertRaises(ValueError):
            board_sweep(text.replace('(end 63 50)', '(end 64 50)'))
        with self.assertRaises(ValueError):
            board_sweep(text.replace('(thickness 1.6)', '(thickness 2.0)'))
        with self.assertRaises(ValueError):
            board_sweep(text + '\n(layer "Edge.Cuts")')


if __name__ == '__main__':
    unittest.main()
