import unittest

from verify_electrical_pcb import board_inventory, compare, netlist_inventory

XML = """<export><components>
<comp ref="U1"><footprint>Test:Module</footprint></comp>
<comp ref="X1"><property name="exclude_from_board"/></comp>
<comp ref="AE1"><footprint>Test:Pinless</footprint></comp>
</components><nets><net name="GND"><node ref="U1" pin="1"/>
<node ref="X1" pin="1"/></net></nets></export>"""

class ElectricalSyncGate(unittest.TestCase):
    def test_match_and_pinless_assembly(self):
        board = '(kicad_pcb (footprint "Test:Module" (property "Reference" "U1") (pad "1" smd rect (net "GND"))) (footprint "Test:Pinless" (property "Reference" "AE1")))'
        self.assertTrue(compare(netlist_inventory(XML), board_inventory(board))["synchronized"])

    def test_missing_and_extra(self):
        result = compare(netlist_inventory(XML), {"ME1": {}})
        self.assertEqual(result["missing"], ["AE1", "U1"])
        self.assertEqual(result["extra"], ["ME1"])
        self.assertFalse(result["synchronized"])

    def test_wrong_net_and_duplicate_pad(self):
        result = compare(netlist_inventory(XML), {"U1": {"1": {"GND", "5V"}}, "AE1": {}})
        self.assertEqual(len(result["pin_net_mismatches"]), 1)
        self.assertFalse(result["synchronized"])

    def test_legacy_numeric_net(self):
        board = '(kicad_pcb (footprint "Test:Module" (fp_text reference U1) (pad "1" smd rect (net 1 "GND"))))'
        self.assertEqual(board_inventory(board), {"U1": {"1": {"GND"}}})

    def test_missing_footprint_rejected(self):
        with self.assertRaises(ValueError):
            netlist_inventory('<export><components><comp ref="U1"/></components></export>')

    def test_duplicate_reference_rejected(self):
        with self.assertRaises(ValueError):
            board_inventory('(kicad_pcb (footprint "a" (property "Reference" "U1")) (footprint "b" (property "Reference" "U1")))')

    def test_candidate_footprint_mismatch(self):
        board = '(kicad_pcb (footprint "Test:Wrong" (property "Reference" "U1") (pad "1" smd rect (net "GND"))) (footprint "Test:Pinless" (property "Reference" "AE1")))'
        result = compare(netlist_inventory(XML), board_inventory(board, include_footprints=True))
        self.assertFalse(result["synchronized"])
        self.assertEqual(result["footprint_mismatches"][0]["ref"], "U1")

    def test_extra_net_on_unlisted_pin(self):
        result = compare(netlist_inventory(XML), {"U1": {"1": {"GND"}, "2": {"5V"}}, "AE1": {}})
        self.assertFalse(result["synchronized"])
        self.assertEqual(result["pin_net_mismatches"][0]["pin"], "2")

    def test_escaped_net_name(self):
        board = r'(kicad_pcb (footprint "Test:Module" (property "Reference" "U1") (pad "1" smd rect (net "A\"B\\C"))))'
        self.assertEqual(board_inventory(board), {"U1": {"1": {'A"B\\C'}}})

if __name__ == "__main__":
    unittest.main()
