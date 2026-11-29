import unittest
from import_electrical_nets import apply_nets

XML = b'''<export><components><comp ref="U1"><footprint>Lib:U</footprint></comp>
<comp ref="AE1"><footprint>Lib:A</footprint></comp>
<comp ref="X1"><property name="exclude_from_board"/></comp></components>
<nets><net name="/S/GND"><node ref="U1" pin="1"/><node ref="X1" pin="1"/></net>
<net name="unconnected-(U1-Pad2)"><node ref="U1" pin="2" pintype="passive+no_connect"/></net></nets></export>'''
BOARD = '''(kicad_pcb (version 20260206)
(footprint "Lib:U" (property "Reference" "U1") (at 4 5) (path "/a/b")
(pad "1" smd rect (at 0 0)) (pad "1" smd rect (at 1 0))
(pad "2" smd rect) (pad "" np_thru_hole circle))
(footprint "Lib:A" (property "Reference" "AE1") (at 9 10)))'''

class ImportTests(unittest.TestCase):
    def test_exact_net_import_and_preserved_geometry(self):
        result, report = apply_nets(BOARD, XML)
        self.assertEqual(result.count('(net "/S/GND")'), 2)
        self.assertEqual(result.count('(net "unconnected-(U1-Pad2)")'), 1)
        self.assertEqual(report["assigned_pad_instances"], 3)
        self.assertEqual(report["unassigned_pad_instances"], 1)
        self.assertEqual(report["components"], 2)
        self.assertEqual(result.replace(' (net "/S/GND")', '').replace(
            ' (net "unconnected-(U1-Pad2)")', ''), BOARD)
        self.assertEqual(apply_nets(result, XML)[0], result)

    def test_reference_or_footprint_mismatch(self):
        for board in (BOARD.replace('"AE1"', '"AE2"'), BOARD.replace('"Lib:U"', '"Lib:Other"')):
            with self.assertRaises(ValueError):
                apply_nets(board, XML)

    def test_missing_pad(self):
        with self.assertRaises(ValueError):
            apply_nets(BOARD.replace('(pad "2" smd rect)', ''), XML)

    def test_existing_wrong_net(self):
        with self.assertRaises(ValueError):
            apply_nets(BOARD.replace('(at 0 0)', '(at 0 0) (net "5V")'), XML)

    def test_no_routing_or_zone(self):
        for kind in ("segment", "arc", "via", "zone", "net"):
            with self.subTest(kind=kind), self.assertRaises(ValueError):
                apply_nets(BOARD[:-1] + " (" + kind + " dummy))", XML)

    def test_wrong_format_and_empty_netlist(self):
        with self.assertRaises(ValueError):
            apply_nets(BOARD.replace("20260206", "20241229"), XML)
        with self.assertRaises(ValueError):
            apply_nets(BOARD, XML[:XML.index(b"<nets>")] + b"<nets/></export>")

    def test_no_connect_name_taken_from_native_xml(self):
        result, _ = apply_nets(BOARD, XML)
        self.assertIn('(net "unconnected-(U1-Pad2)")', result)

    def test_nonplated_pad_refused(self):
        with self.assertRaises(ValueError):
            apply_nets(BOARD.replace('(pad "2" smd rect)', '(pad "2" np_thru_hole circle)'), XML)

if __name__ == "__main__":
    unittest.main()
