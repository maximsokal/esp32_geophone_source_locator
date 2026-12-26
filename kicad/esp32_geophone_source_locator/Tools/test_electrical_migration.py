"""Static checks for migrated module footprints; not a KiCad ERC/DRC substitute."""
import re
import unittest
from collections import Counter
from pathlib import Path

from activate_vendor_models import spans

ROOT = Path(__file__).resolve().parents[1]
LIB = ROOT / "Libraries/Diploma_Electrical.pretty"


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
        symbol = find_instance(read(ROOT / "Schematics" / sheet_name), ref)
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
        original = read(ROOT / "Libraries/PCM_Espressif.pretty/ESP32-S3-DevKitC.kicad_mod")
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


    def test_xiao_candidates(self):
        import json
        contract = json.loads(read(ROOT / "Tools/xiao_module_pin_contract.json"))
        for kind, count in [("DIP", 14), ("SMD", 34)]:
            fp = read(LIB / ("XIAO_nRF54L15_" + kind + ".kicad_mod"))
            self.assertEqual(set(pad_names(fp)), {str(i) for i in range(1, count + 1)})
            self.assertEqual(len(pad_names(fp)), 28 if kind == "DIP" else 34)
            paths = re.findall(r'\(model\s+"\$\{KIPRJMOD\}/([^"]+)"', fp)
            self.assertEqual(paths, ["3dmodels/controllers/XIAO_nRF54L15.step"])
            self.assertTrue((ROOT / paths[0]).is_file())
            self.assertNotIn("AMZPATH", fp)
        sheet = read(ROOT / "Schematics" / "remote_sensor_node.kicad_sch")
        symbol = find_instance(sheet, "U301")
        symbol_pins = set(re.findall(r'\(pin\s+"([^"]+)"', symbol))
        self.assertEqual(symbol_pins, set(contract["physical"]["smdPins"]))
        self.assertEqual(symbol_pins, set(contract["schematic"]["pins"]))
        self.assertIn('(property "Footprint" "Diploma_Electrical:XIAO_nRF54L15_SMD"', symbol)
        rf = find_instance(sheet, "X302")
        self.assertIn('(on_board no)', rf)
        self.assertIn('(in_bom no)', rf)
        self.assertEqual(re.findall(r'\(pin\s+"([^"]+)"', rf), ["Ext_Antenna"])
        self.assertEqual(contract["status"], "assigned_smd_pending_kicad_validation")
        self.assertIn('D9/P2.04/SPI_MISO', sheet)
        self.assertNotIn('D9/P2.02/SPI_MISO', sheet)
        self.assertNotIn('D9/P2.02/SPI_MISO', read(ROOT / "Libraries/Diploma_Custom.kicad_sym"))


    def test_pocketbeagle_single_module(self):
        sheet = read(ROOT / "Schematics" / "PocketBeagle2_A1.kicad_sch")
        units = [sheet[a:b] for a, b in spans(sheet)
                 if re.match(r'\(symbol\s', sheet[a:b])
                 and '(lib_id "Diploma_PB2:PB2_A1_Module")' in sheet[a:b]]
        self.assertEqual(len(units), 2)
        self.assertEqual({re.search(r'\(unit\s+(\d+)\)', u).group(1) for u in units}, {"1", "2"})
        for unit in units:
            self.assertIn('(property "Reference" "J101"', unit)
            self.assertIn('(on_board yes)', unit)
            self.assertIn('(property "Footprint" "Diploma_Electrical:PocketBeagle2_A1_72pin_candidate"', unit)
        pins = [pin for unit in units for pin in re.findall(r'\(pin\s+"([^"]+)"', unit)]
        footprint = read(LIB / "PocketBeagle2_A1_72pin_candidate.kicad_mod")
        self.assertEqual(len(pins), 72)
        self.assertEqual(len(set(pins)), 72)
        self.assertEqual(set(pins), set(pad_names(footprint)))
        self.assertIn("PocketBeagle2_EVT.stp", footprint)

    def test_dat378_four_modules(self):
        import json
        contract = json.loads(read(ROOT / "Tools/dat378_module_contract.json"))
        sheet = read(ROOT / "Schematics" / "geophone_preamps.kicad_sch")
        footprint = read(LIB / "DAT378_AD620_8pin_candidate.kicad_mod")
        self.assertEqual(Counter(pad_names(footprint)), Counter({"VIN":1,"GND":3,"S-":1,"S+":1,"V-":1,"VOUT":1}))
        for channel in contract["channels"]:
            instance = find_instance(sheet, channel["reference"])
            self.assertIn('(property "Footprint" "Diploma_Electrical:DAT378_AD620_8pin_candidate"', instance)
            self.assertEqual(set(re.findall(r'\(pin\s+"([^"]+)"', instance)), set(pad_names(footprint)))
            self.assertIn('(on_board yes)', instance)
            self.assertIn('(property "Value" "10"', find_instance(sheet, channel["powerResistor"]))
        self.assertEqual(len(contract["channels"]), 4)
        self.assertTrue((ROOT / contract["archive"]).is_file())
        self.assertNotIn('(lib_id "Amplifier_Instrumentation:AD620")', sheet)
        self.assertNotIn('(lib_id "Amplifier_Operational:LM358")', sheet)
        self.assertIn('(property "Sheetfile" "rj45_remotes.kicad_sch"', sheet)
        for net in contract["originalGlobalNets"]:
            self.assertIn('(global_label "' + net + '"', sheet)

    def test_ad7606_f4_module(self):
        import json
        contract = json.loads(read(ROOT / "Tools/ad7606_module_contract.json"))
        sheet = read(ROOT / "Schematics" / "AD7606_ADC.kicad_sch")
        footprint = read(LIB / "HW_AD7606_F4_candidate.kicad_mod")
        instance = find_instance(sheet, "U5")
        self.assertEqual(len(pad_names(footprint)), 46)
        self.assertEqual(set(pad_names(footprint)), set(contract["netMap"]))
        self.assertEqual(set(re.findall(r'\(pin\s+"([^"]+)"', instance)), set(pad_names(footprint)))
        self.assertIn('(property "Footprint" "Diploma_Electrical:HW_AD7606_F4_candidate"', instance)
        for ref in contract["keptExternalRefs"]:
            find_instance(sheet, ref)
        self.assertEqual([contract["netMap"][p] for p in ("V1","V2","V5","V6")], ["ADC_CH1","ADC_CH2","ADC_CH3","ADC_CH4"])
        self.assertEqual(contract["netMap"]["CVA"], contract["netMap"]["CVB"])
        self.assertEqual(contract["netMap"]["DB7"], "AD7606_MISO")
        self.assertEqual(contract["netMap"]["DB8"], "AD7606_DOUTB")
        self.assertTrue((ROOT / contract["archive"]).is_file())
        self.assertTrue((ROOT / contract["modelPath"]).is_file())
        self.assertIn("(fp_rect (start -20.2 -15.2) (end 20.2 15.2)", footprint)
        self.assertIn('(symbol "HW_AD7606_F4_Module_0_1" (rectangle (start -25.4 52.07) (end 25.4 -52.07)', sheet)
        self.assertIn('(symbol "HW_AD7606_F4_Module_0_1" (rectangle (start -25.4 52.07) (end 25.4 -52.07)', read(ROOT / "Libraries/Diploma_Custom.kicad_sym"))

    def test_cjmcu_9548_module(self):
        import json
        contract = json.loads(read(ROOT / "Tools/cjmcu_9548_module_contract.json"))
        sheet = read(ROOT / "Schematics" / "rj45_remotes.kicad_sch")
        instance = find_instance(sheet, "U19")
        fp = read(LIB / "CJMCU_9548_24pin_candidate.kicad_mod")
        self.assertEqual(len(pad_names(fp)), 24)
        self.assertEqual(set(pad_names(fp)), set(re.findall(r'\(pin\s+"([^"]+)"', instance)))
        self.assertIn('(property "Footprint" "Diploma_Electrical:CJMCU_9548_24pin_candidate"', instance)
        for item in contract["correctedChannelLabels"]:
            x, y = item["at"]
            matches = re.findall(r'\(label\s+"' + item["to"] + r'"\s+\(at\s+([\d.]+)\s+([\d.]+)', sheet)
            self.assertIn((float(x), float(y)), [(float(a),float(b)) for a,b in matches])
        self.assertTrue((ROOT / contract["modelPath"]).is_file())

    def test_sensor_module_footprints(self):
        import json
        contract = json.loads(read(ROOT / "Tools/sensor_module_migration_contract.json"))
        for section, fp_name, cases in [
            ("bmi", "GY_BMI160_12pin_candidate", [("remote_sensor_node.kicad_sch", "U18")]),
            ("bmp", "GY_BMP280_6pin_candidate", [("remote_sensor_node.kicad_sch", "U120"), ("MAIN_PERIPHERALS_POWER.kicad_sch", "U305")]),
        ]:
            fp = read(LIB / (fp_name + ".kicad_mod"))
            expected = {p["name"] for p in contract[section]["pads"]}
            self.assertEqual(set(pad_names(fp)), expected)
            for sheet, ref in cases:
                inst = find_instance(read(ROOT / "Schematics" / sheet), ref)
                self.assertEqual(set(re.findall(r'\(pin\s+"([^"]+)"', inst)), expected)
                self.assertIn('Diploma_Electrical:' + fp_name, inst)
        ina = read(LIB / "INA3221_10terminal_candidate.kicad_mod")
        self.assertEqual(set(pad_names(ina)), {p["name"] for p in contract["ina"]["pads"]})
        self.assertEqual(contract["ina"]["status"], "assigned_black_board_candidate_pending_hardware")
        module = self.check_mapping("MAIN_PERIPHERALS_POWER.kicad_sch", "U21",
                                    contract["ina"]["activeFootprint"])
        self.assertEqual(set(pad_names(module)), set(contract["ina"]["pinMap"].values()))
        self.assertEqual(len(pad_names(module)), 17)
        self.assertEqual(Counter(pad_names(module))["GND"], 3)
        sheet = read(ROOT / "Schematics" / "MAIN_PERIPHERALS_POWER.kicad_sch")
        archive = read(ROOT / contract["ina"]["archive"])
        for ref in contract["ina"]["internalShunts"]:
            inst = find_instance(sheet, ref)
            self.assertIn("(on_board no)", inst)
            self.assertIn("(in_bom no)", inst)
            self.assertIn('(property "Value" "0.1"', inst)
        for node in ("wire", "junction", "no_connect"):
            def nodes(source):
                return [source[a:b] for a,b in spans(source)
                        if re.match(r'\(' + node + r'\s', source[a:b])]
            # The removed SD module owned one NC marker. Preserve every other connection.
            expected=[item for item in nodes(archive) if not item.startswith("(no_connect (at 111.76 77.47)")]
            self.assertTrue(all(item in nodes(sheet) for item in expected))
        self.assertIn("firmware inverts CH2/CH3", contract["ina"]["blocked"])

    def test_filter_and_geophone(self):
        self.check_mapping("MAIN_PERIPHERALS_POWER.kicad_sch", "U304", "LC_EMI_4A_4terminal_candidate")
        self.check_mapping("remote_sensor_node.kicad_sch", "GEO1", "ZF24HP_2terminal_candidate")

    def test_pb2_replaces_prod589(self):
        power=read(ROOT / "Schematics" / "MAIN_PERIPHERALS_POWER.kicad_sch")
        for marker in ("U303", "PROD589", '(global_label "SD_CS"', "(no_connect (at 111.76 77.47)"):
            self.assertNotIn(marker,power)
        self.assertIn('(name "SD_CS"',power)  # Unused pin on the TFT module.
        self.assertNotIn("SD_CS",read(ROOT / "Schematics" / "ESP32-S3 MAIN.kicad_sch"))
        self.assertIn("microSD",power)

    def test_ili9341_module(self):
        fp = self.check_mapping("MAIN_PERIPHERALS_POWER.kicad_sch", "U24", "ILI9341_28_18pin_candidate")
        self.assertEqual(set(pad_names(fp)), {str(i) for i in range(1,19)})
        sheet = read(ROOT / "Schematics" / "MAIN_PERIPHERALS_POWER.kicad_sch")
        for name in ("T_CLK","T_CS","T_DIN","T_DO","T_IRQ"):
            self.assertIn('(name "' + name + '"', sheet)

    def test_ks0466_module(self):
        fp = self.check_mapping("MAIN_PERIPHERALS_POWER.kicad_sch", "U306", "KS0466_3pin_candidate")
        self.assertEqual(set(pad_names(fp)), {"S","V","G"})
        sheet = read(ROOT / "Schematics" / "MAIN_PERIPHERALS_POWER.kicad_sch")
        for ref in ["SW8","SW9","SW10","SW11","SW12","R28","R19","R18","R17","R16"]:
            self.assertNotIn('(property "Reference" "' + ref + '"', sheet)
        find_instance(sheet, "SW13")
        self.assertIn('(global_label "KEYPAD_ADC"', sheet)
        self.assertTrue((ROOT / "Tools/validation/MAIN_PERIPHERALS_POWER_before_keypad_module.kicad_sch.in").is_file())

    def test_rj45_module_boundaries(self):
        sheet = read(ROOT / "Schematics" / "rj45_remotes.kicad_sch")
        units = [sheet[a:b] for a,b in spans(sheet)
                 if re.match(r'\(symbol\s', sheet[a:b])
                 and '(lib_id "Diploma_Custom:KLS12_108_1x4")' in sheet[a:b]]
        self.assertEqual(len(units), 4)
        self.assertEqual({re.search(r'\(unit\s+(\d+)\)', u).group(1) for u in units}, {"1","2","3","4"})
        for unit in units:
            self.assertIn('(property "Reference" "J2"', unit)
        pins = [p for u in units for p in re.findall(r'\(pin\s+"([^"]+)"', u)]
        fp = read(LIB / "KLS12_108_1x4_52pin_candidate.kicad_mod")
        self.assertEqual(len(pins), 52)
        self.assertEqual(set(pins), set(pad_names(fp)))
        remote = read(LIB / "RJ45_single_9pin_candidate.kicad_mod")
        symbol = find_instance(read(ROOT / "Schematics" / "remote_sensor_node.kicad_sch"), "J6")
        self.assertIn("Diploma_Electrical:RJ45_single_9pin_candidate", symbol)
        self.assertEqual(set(re.findall(r'\(pin\s+"([^"]+)"', symbol)), set(pad_names(remote)) - {""})
        self.assertEqual(set(pad_names(remote)) - {""}, {str(i) for i in range(1,9)} | {"SH"})

    def test_four_remote_signal_hierarchy(self):
        import json
        contract = json.loads(read(ROOT / "Tools/rj45_module_contract.json"))
        parent = read(ROOT / "Schematics" / "rj45_remotes.kicad_sch")
        child = read(ROOT / "Schematics" / "remote_sensor_node.kicad_sch")
        sheets = [parent[a:b] for a,b in spans(parent)
                  if re.match(r'\(sheet\s', parent[a:b])]
        self.assertEqual(len(sheets), 4)
        self.assertEqual(set(re.findall(r'\(hierarchical_label "([^"]+)"', child)),
                         {"GEO_P", "GEO_N", "TCAx_SCL", "TCAx_SDA"})
        self.assertNotIn('(global_label "GEO', child)
        self.assertEqual(contract["harnessStatus"], "unverified_conflict_do_not_energize")
        refs = []
        symbols = [child[a:b] for a,b in spans(child)
                   if re.match(r'\(symbol\s', child[a:b])]
        self.assertEqual(len(symbols), 21)
        self.assertNotIn("0805", child)
        self.assertEqual({re.search(r'\(property "Reference" "([^"]+)"', node)[1]
                          for node in symbols if '(lib_id "Device:R")' in node},
                         {"R9", "R10", "R11", "R12", "R13", "R14", "R15"})
        self.assertFalse(any('(lib_id "Device:C")' in node for node in symbols))
        for entry in contract["remoteHierarchy"]["instances"]:
            sheet, = [s for s in sheets if '(uuid "' + entry["uuid"] + '")' in s]
            self.assertIn('(property "Sheetname" "' + entry["name"] + '"', sheet)
            self.assertIn('(page "' + str(entry["page"]) + '")', sheet)
            self.assertEqual(set(re.findall(r'\(pin "([^"]+)"', sheet)), set(entry["signals"]))
            for net in entry["signals"].values():
                self.assertGreaterEqual(len(re.findall(r'\((?:global_label|label) "' + net + '"', parent)), 2)
            for symbol in symbols:
                matches = re.findall(r'\(path "[^"]*/' + entry["uuid"] +
                                     r'"\s*\(reference "([^"]+)"\)', symbol)
                self.assertTrue(matches)
                refs.append(matches[0])
        self.assertEqual(len(refs), len(set(refs)))
        self.assertEqual(len(refs), 84)

    def test_main_xiao_upstream_module(self):
        import json
        contract = json.loads(read(ROOT / "Tools/xiao_module_pin_contract.json"))["main"]
        sheet = read(ROOT / "Schematics" / contract["sheet"])
        parent = read(ROOT / "Schematics" / "ESP32-S3 MAIN.kicad_sch")
        self.check_mapping(contract["sheet"], contract["reference"], "XIAO_nRF54L15_SMD")
        self.assertIn('(property "Sheetfile" "XIAO_MAIN.kicad_sch"', parent)
        self.assertIn('(uuid "' + contract["sheetUuid"] + '")', parent)
        self.assertEqual(set(re.findall(r'\(global_label "([^"]+)"', sheet)),
                         {"I2C_SDA", "I2C_SCL", "GND", "ESP32_5V"})
        for label in list(contract["signalsByPin"].values())[:3]:
            self.assertIn('(label "' + label + '"', sheet)
        self.assertNotIn('(global_label "+3.3V"', sheet)
        self.assertNotIn('(global_label "SYS_5V_SW"', sheet)
        self.assertNotIn("PB2_UART", sheet)
        self.assertNotIn("REMOTE_LOCAL_", sheet)

    def test_ups_and_two_removable_cells(self):
        import json
        contract = json.loads(read(ROOT / "Tools/ups_module_contract.json"))
        sheet = read(ROOT / "Schematics" / "MAIN_PERIPHERALS_POWER.kicad_sch")
        ups = self.check_mapping("MAIN_PERIPHERALS_POWER.kicad_sch", "U308",
                                 "AOC940_UPS_6contact_candidate")
        self.assertEqual(set(pad_names(ups)), {"1", "2", "B1+", "B1-", "B2+", "B2-"})
        for cell in contract["cells"]:
            fp = self.check_mapping("MAIN_PERIPHERALS_POWER.kicad_sch",
                                    cell["reference"], "EVE_INR18650_30P_2contact_candidate")
            self.assertEqual(set(pad_names(fp)), {"1", "2"})
            for name in cell["pinMap"].values():
                self.assertEqual(len(re.findall(r'\(label "' + re.escape(name) + '"', sheet)), 2)
        self.assertIn('(label "UPS_5V_OUT"', sheet)
        self.assertEqual(contract["ups"]["internalTopology"], "unverified")
        self.assertTrue((ROOT / contract["archive"]).is_file())
        self.assertEqual(contract["status"], "assembly_candidates_not_for_fabrication")

    def test_missing_passive_footprints_assigned(self):
        import json
        contract = json.loads(read(ROOT / "Tools/passive_module_contract.json"))
        self.assertEqual(contract["templateCount"], len(contract["assignments"]))
        self.assertEqual(contract["physicalCount"], sum(len(x["instances"]) for x in contract["assignments"]))
        self.assertEqual(contract["templateCount"], 27)
        self.assertEqual(contract["physicalCount"], 60)
        for item in contract["assignments"]:
            fp = self.check_mapping(item["sheet"], item["reference"], item["footprint"])
            self.assertEqual(set(pad_names(fp)), {"1", "2"})
            self.assertIn('(property "Value" "' + item["value"] + '"',
                          find_instance(read(ROOT / "Schematics" / item["sheet"]), item["reference"]))
        for name in sorted({item["sheet"] for item in contract["assignments"]}):
            sheet = read(ROOT / "Schematics" / name)
            for a, b in spans(sheet):
                symbol = sheet[a:b]
                if (re.match(r'\(symbol\s', symbol) and "(on_board yes)" in symbol
                        and re.search(r'\(lib_id "Device:(?:R|LED|C|C_Polarized)"\)', symbol)):
                    self.assertRegex(symbol, r'\(property "Footprint" "[^"]+"')
        for ref in contract["excludedInternalShunts"]:
            symbol = find_instance(read(ROOT / "Schematics" / "MAIN_PERIPHERALS_POWER.kicad_sch"), ref)
            self.assertIn("(on_board no)", symbol)
            self.assertIn("(in_bom no)", symbol)

    def test_panel_switch_and_offboard_antenna_assemblies(self):
        import json
        contract = json.loads(read(ROOT / "Tools/switch_antenna_contract.json"))
        fp = self.check_mapping("MAIN_PERIPHERALS_POWER.kicad_sch", "SW13",
                                "PBS33B_2terminal_candidate")
        self.assertEqual(set(pad_names(fp)), {"1", "2"})
        antenna = contract["antenna"]
        self.assertEqual(len(antenna["instances"]), 5)
        for sheet, physical, logical, port in [
            ("XIAO_MAIN.kicad_sch", "AE5001", "XRF5001", "XRF5002"),
            ("remote_sensor_node.kicad_sch", "AE1", "XRF1", "X302"),
        ]:
            self.check_mapping(sheet, physical, "External_2p4GHz_Antenna_Envelope_assembly")
            source = read(ROOT / "Schematics" / sheet)
            for ref in (logical, port):
                instance = find_instance(source, ref)
                self.assertIn("(on_board no)", instance)
                self.assertIn("(in_bom no)", instance)
            self.assertIn("(in_bom yes)", find_instance(source, physical))
        self.assertEqual(pad_names(read(LIB / "External_2p4GHz_Antenna_Envelope_assembly.kicad_mod")), [])
        self.assertTrue((ROOT / antenna["model"]).is_file())

if __name__ == "__main__":
    unittest.main()
