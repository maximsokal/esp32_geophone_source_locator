"""Static checks for migrated module footprints; not a KiCad ERC/DRC substitute."""
import re
import unittest
from collections import Counter
from pathlib import Path

from activate_vendor_models import spans

ROOT = Path(__file__).resolve().parent
LIB = ROOT / "Diploma_Electrical.pretty"


def read(path):
    return path.read_text(encoding="utf-8")


def find_instance(sheet, reference):
    nodes = [sheet[a:b] for a, b in spans(sheet)]
    matches = [node for node in nodes if re.match(r'\(symbol\s', node)
               and re.search(r'\(property\s+"Reference"\s+"' + re.escape(reference) + '"', node)]
    if len(matches) != 1:
        raise ValueError("Expected one instance: " + reference)
    return matches[0]


def pad_names(footprint):
    return re.findall(r'\(pad\s+"([^"]+)"', footprint)


class MigratedFootprints(unittest.TestCase):
    def check_mapping(self, sheet_name, ref, name):
        symbol = find_instance(read(ROOT / sheet_name), ref)
        footprint = read(LIB / (name + ".kicad_mod"))
        self.assertIn('(property "Footprint" "Diploma_Electrical:' + name + '"', symbol)
        self.assertEqual(set(re.findall(r'\(pin\s+"([^"]+)"', symbol)), set(pad_names(footprint)))
        self.assertNotIn("board_only", footprint)
        paths = re.findall(r'\(model\s+"\$\{KIPRJMOD\}/([^"]+)"', footprint)
        self.assertTrue(paths)
        for path in paths:
            self.assertTrue((ROOT / path).is_file(), path)
        return footprint

    def test_esp32(self):
        derived = self.check_mapping("ESP32-S3 MAIN.kicad_sch", "U22", "ESP32_S3_DevKitC")
        original = read(ROOT / "PCM_Espressif.pretty/ESP32-S3-DevKitC.kicad_mod")
        self.assertEqual(re.findall(r'\(pad[^\n]+', derived), re.findall(r'\(pad[^\n]+', original))
        self.assertEqual(len(pad_names(derived)), 44)

    def test_pololu(self):
        footprint = self.check_mapping("MAIN_PERIPHERALS_POWER.kicad_sch", "U302", "Pololu_2808_LV")
        self.assertEqual(Counter(pad_names(footprint)), Counter(VIN=2, VOUT=2, GND=4, ON=1, OFF=1, CTRL=1, A=1, B=1))
        pads = re.findall(r'\(pad\s+"([^"]+)"\s+thru_hole\s+\w+\s+\(at\s+([-\d.]+)\s+([-\d.]+)\)', footprint)
        expected = {}
        for x, names in [(-6.35, ["VIN","VIN","GND","GND","ON","OFF","CTRL"]),
                         (6.35, ["VOUT","VOUT","GND","GND","B","A"])]:
            for i, name in enumerate(names):
                expected[(x, round(-7.62 + i * 2.54, 2))] = name
        self.assertEqual({(float(x),float(y)): name for name,x,y in pads}, expected)


if __name__ == "__main__":
    unittest.main()
