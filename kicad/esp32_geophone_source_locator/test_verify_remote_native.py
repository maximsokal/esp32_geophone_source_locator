import tempfile
import json
import unittest
from pathlib import Path

from verify_remote_native import compare_partition, report_clean, run_gate


class NativeGateTests(unittest.TestCase):
    def setUp(self):
        self.mapping = {'main': {'J': {'1': 'g', '2': 'x'}}, 'indicator': {'L': {'1': 'g'}}}

    def test_renamed_nets(self):
        compare_partition(self.mapping, {'main': {'J': {'1': 'earth', '2': 'single'}}, 'indicator': {'L': {'1': 'earth'}}})

    def test_missing_singleton(self):
        with self.assertRaises(ValueError):
            compare_partition(self.mapping, {'main': {'J': {'1': 'g', '2': ''}}, 'indicator': {'L': {'1': 'g'}}})

    def test_cross_board_split(self):
        with self.assertRaises(ValueError):
            compare_partition(self.mapping, {'main': {'J': {'1': 'g', '2': 'x'}}, 'indicator': {'L': {'1': 'other'}}})

    def test_clean_drc(self):
        self.assertTrue(report_clean({'violations': [], 'unconnected_items': []}, 'drc'))

    def test_unconnected_drc(self):
        self.assertFalse(report_clean({'violations': [], 'unconnected_items': [{}]}, 'drc'))

    def test_clean_erc(self):
        self.assertTrue(report_clean({'sheets': [{'violations': []}]}, 'erc'))

    def test_erc_violation(self):
        self.assertFalse(report_clean({'sheets': [{'violations': [{}]}]}, 'erc'))

    def test_missing_cli_blocks_export(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'project'
            root.mkdir()
            out = Path(tmp) / 'out'
            self.assertEqual(run_gate(root, out, 'definitely-missing-kicad-cli'), 2)
            report = json.loads((out / 'gate.json').read_text(encoding='utf-8'))
            self.assertEqual(report['status'], 'blocked')
            self.assertEqual(report['stepExports'], [])


if __name__ == '__main__':
    unittest.main()
