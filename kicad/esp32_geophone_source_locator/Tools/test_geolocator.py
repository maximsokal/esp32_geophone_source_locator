"""Mechanical view consistency. For solid clearances run verify_geolocator_remote.py."""
from assembly_views import board_path
from collections import Counter
import json
import re
import unittest
from pathlib import Path

from mechanical_clearance_audit import parse_footprints as read_models
from verify_electrical_pcb import children


def parse_footprints(text):
    # Bare, unplated screw holes have no STEP model. Verify those separately.
    holes = [fp for fp in children(text, "footprint") if fp.startswith('(footprint "MainFit:Mount_')]
    for fp in holes:
        if fp.count("(pad ") != 1 or "np_thru_hole" not in fp or "(model " in fp:
            raise ValueError("Not a bare mounting hole")
        text = text.replace(fp, "")
    for fp in children(text,"footprint"):
        if fp.startswith('(footprint "MainFit:Wire_'):
            if len(children(fp,"pad"))!=int(fp.split("_")[1]) or "(model " in fp:
                raise ValueError("Invalid bare harness termination")
            text=text.replace(fp,"")
        if fp.startswith(('(footprint "RemoteCompact:Wire_', '(footprint "RemoteCompact:M2_Clearance"')):
            if not children(fp,"pad") or "(model " in fp:
                raise ValueError("Expected a bare REMOTE termination or mounting hole")
            text=text.replace(fp,"")
    return read_models(text)


ROOT = Path(__file__).resolve().parents[1]


def view(name):
    return board_path(name).read_text(encoding="utf-8")


class GeolocatorAssembly(unittest.TestCase):
    def test_board_fields_and_ids(self):
        folders = (ROOT, ROOT/"PCB_MAIN", ROOT/"PCB_REMOTE", ROOT/"3D_Assembly")
        paths = [p for folder in folders for p in folder.glob("*.kicad_pcb")]
        self.assertEqual(len(paths), 14)
        for path in paths:
            with self.subTest(board=path.name):
                text = path.read_text("utf8")
                ids = re.findall(r'\(uuid "([^"]+)"', text)
                self.assertTrue(ids)
                self.assertEqual(len(ids), len(set(ids)))
                for fp in children(text, "footprint"):
                    for prop in children(fp, "property"):
                        if re.match(r'\(property "(Reference|Value)"', prop) and ".Fab" in prop and '""' not in prop:
                            self.assertIn("(hide yes)", prop)

    def test_copper_matches_carriers(self):
        # Compare coordinates in the carrier frame, independent of projection code.
        def copper(text, namespace="", dx=0, dy=0):
            result = Counter()
            for obj in children(text,"segment") + children(text,"via"):
                name = re.search(r'\(net "([^"]+)"', obj)[1]
                if not name.startswith(namespace):
                    continue
                points = tuple((round(float(x)-dx, 6), round(float(y)-dy, 6))
                               for x,y in re.findall(r'\((?:at|start|end) ([-.\d]+) ([-.\d]+)', obj))
                size = re.search(r'\((?:size|width) ([\d.]+)', obj)[1]
                layer = re.search(r'\(layers? "([^"]+)"', obj)[1]
                result[name[len(namespace):], points, float(size), layer] += 1
            return result

        base = ("main_analog", 8, 6)
        copies = {
            "geolocator_main": [base], "main_closed": [base],
            "main_layers": [base, ("main_selftest",166,6), ("main_pb2",248,6)],
            "geolocator_remote": [("remote_compact_main",0,0)],
            "geolocator": [("main_analog",148,26)] + [
                (f"REMOTE{i}_remote_compact_main", x, y)
                for i,(x,y) in enumerate([(83,22),(337,22),(83,138),(337,138)],1)]
        }
        for board, cards in copies.items():
            text = view(board)
            total = 0
            for name, dx, dy in cards:
                source = copper(view(re.sub(r"^REMOTE\d+_", "", name)))
                self.assertTrue(source)
                self.assertEqual(source, copper(text, name+"/", dx, dy), name)
                total += sum(source.values())
            self.assertEqual(total, sum(copper(text).values()), board)

    def test_inventory_and_four_copies(self):
        inventory = json.loads((ROOT / "Tools/pcb_assembly_inventory.json").read_text(encoding="utf-8"))
        refs = {p["reference"] for p in inventory["components"] if p["group"] == "REMOTE_1"}
        single = parse_footprints(view("geolocator_remote"))
        retired = {"C101", "C102", "C303", "C304", "C305", "R25", "R26", "R27",
                       "R120", "R121", "R122", "R123"}
        self.assertFalse(retired & refs)
        self.assertEqual(refs - set(single), set())
        self.assertEqual(set(single) - refs, {"TRAY", "HOOD", "INDICATOR", "RETAINER"})
        self.assertGreater(single["U18"][0][0], single["U120"][0][0])
        self.assertLess(single["U18"][0][0], single["U301"][0][0])
        self.assertGreater(single["U18"][0][1], single["GEO1"][0][1]+13)
        full = parse_footprints(view("geolocator"))
        for i in range(1, 5):
            prefix = f"REMOTE{i}_"
            (cx, cy, _), _ = full[prefix + "GEO1"]
            for ref, ((x, y, angle), models) in single.items():
                (u, v, a), repeated = full.pop(prefix + ref)
                self.assertAlmostEqual(x - 50, u - cx)
                self.assertAlmostEqual(y - 50, v - cy)
                self.assertEqual((angle, models), (a, repeated))
        original = parse_footprints(view("geolocator_main"))
        self.assertEqual(set(full), set(original))
        for ref, ((x, y, a), models) in full.items():
            (u, v, b), before = original[ref]
            self.assertAlmostEqual(x - u, 140)
            self.assertAlmostEqual(y - v, 20)
            self.assertEqual((a, models), (b, before))

    def test_main_modules_and_layers(self):
        parts = parse_footprints(view("geolocator_main"))
        self.assertNotIn("U303", parts)
        self.assertFalse(any("PROD589" in str(entry) for entry in parts.values()))
        self.assertEqual(len(parts), 129)
        for ref, name in (("J101", "PocketBeagle2"), ("U401", "MCP4725"), ("ADS1", "ADS1015"),
                          ("U5", "AD7606"), ("AE5001", "Whip"), ("U307", "XIAO")):
            self.assertTrue(parts[ref][1][0][0].endswith("/" + name + ".step"))
        for ref in ("U6", "U9", "U12", "U15"):
            self.assertTrue(parts[ref][1][0][0].endswith("/AD620.step"))
        for ref in ("ADS1", "U401", "U22", "U305", "U302", "U21"):
            self.assertEqual(parts[ref][0][1], parts["PCB_control"][0][1])
            self.assertEqual(parts[ref][1][0][-1], (90, 0, 0))
        for ref,z in [("PCB_selftest",25), ("J101",50), ("PCB_pb2",50)]:
            self.assertEqual(parts[ref][1][0][1][2],z)
        self.assertEqual(parse_footprints(view("main_closed")), parts)
        for name, hidden in (("geolocator_main",True), ("main_closed",False)):
            models = [m for fp in children(view(name),"footprint") for m in children(fp,"model")]
            self.assertEqual([m.split('"')[1].split('/')[-1] for m in models if "(hide yes)" in m],
                             ["Lid.step"] if hidden else [])
        self.assertEqual((set(parse_footprints(view("main_layers"))) - {"LOWER_MOUNTS"}) | {"PCB_pb2","PCB_selftest","SUPPORTS_MAIN"}, set(parts))

    def test_rear_panel_and_internal_whip(self):
        remote = parse_footprints(view("geolocator_remote"))
        for name, center in (("geolocator_main",120), ("main_closed",120),
                             ("main_layers",120), ("geolocator",260)):
            parts = parse_footprints(view(name))
            self.assertEqual(parts["AE5001"][1][0][0], remote["AE1"][1][0][0])
            self.assertEqual(parts["AE5001"][1][0][-1], (0,0,-90))
            for ref in ("J2", "PCB_ports", "PCB_signals"):
                self.assertEqual(parts[ref][0][0], center)
            xs = [parts[ref][0][0] for ref in ("D201","D202","D203","NRF_LED1","NRF_LED2","NRF_LED3")]
            self.assertEqual(sum(xs), center * 6)
            self.assertAlmostEqual(parts["SW13"][1][0][1][2], 34.6)

    def test_keypad_fasteners(self):
        for name in ("geolocator_main","main_layers","main_closed","geolocator"):
            parts = parse_footprints(view(name))
            (cx,cy,_),_ = parts["U306"]
            bolts = [v for ref,v in parts.items() if ref.startswith("KEY_BOLT")]
            self.assertEqual(len(bolts),4,name)
            positions = set()
            for (x,y,_),models in bolts:
                self.assertTrue(models[0][0].endswith("/KeyBolt.step"))
                self.assertAlmostEqual(y-cy,86.15)
                positions.add((x-cx,models[0][1][2]))
            self.assertEqual(positions,{(x,z) for x in (-30,30) for z in (1,29)})

    def test_panel_fasteners_and_signal_pins(self):
        for name in ("geolocator_main","main_layers","main_closed","geolocator"):
            parts = parse_footprints(view(name))
            for ref in ("PORT_BRACKETS","PORT_SCREWS","SIDE_SCREWS"):
                self.assertIn(ref, parts.keys(), ref)
                self.assertEqual(parts[ref][0],parts["BASE_MAIN"][0])
            self.assertEqual(parts["JSIG"][0], parts["PCB_signals"][0])
            self.assertEqual(parts["JSIG"][1][0][-1],(90,0,0))
        board = view("main_signals")
        fp = next(f for f in children(board,"footprint") if '"JSIG"' in f)
        locations = re.findall(r'\(pad "(\d+)" thru_hole \w+ \(at ([-.\d]+) ([-.\d]+)\)',fp)
        self.assertEqual(len(locations),8)
        self.assertEqual({int(n) for n,_,_ in locations},set(range(1,9)))
        self.assertEqual({(float(x),float(y)) for _,x,y in locations},
                         {(x,y) for x in (-3.81,-1.27,1.27,3.81) for y in (-1.27,1.27)})

    def test_rf_hole_and_keycaps(self):
        for name in ("main_analog", "geolocator_main", "main_closed", "main_layers", "geolocator"):
            text = view(name)
            parts = parse_footprints(text)
            jack, whip = parts["JRF_MAIN"], parts["AE5001"]
            x,y,_ = jack[0]
            self.assertEqual((x-parts["U307"][0][0],y-parts["U307"][0][1]),(16,16))
            self.assertEqual(whip[0][:2], (x+7.5,y))
            self.assertEqual(whip[1][0][-1], (0,0,-90))
            self.assertEqual(text.count('(drill 6.5)'),1)
            rf = next(fp for fp in children(text,"footprint") if '"JRF_MAIN"' in fp)
            self.assertIn('np_thru_hole circle (at 0 0) (size 6.5 6.5) (drill 6.5)',' '.join(rf.split()))
            if name != "main_analog":
                for key in ("Left","Up","Down","Right","OK"):
                    self.assertTrue(parts["CAP_"+key][1][0][0].endswith("/Cap"+key+".step"))

    def test_main_carrier_drills(self):
        for name, counts in {"analog": (179,11), "selftest": (198,8), "pb2": (87,4),
                             "control": (159,4), "ports": (80,4), "signals": (32,4)}.items():
            text = view("main_" + name)
            self.assertEqual((text.count(" thru_hole "), text.count(" np_thru_hole ")), counts, name)
            self.assertNotIn(" smd ", text)
            for part in parse_footprints(text).values():
                self.assertTrue((board_path(name).parent / part[1][0][0]).is_file())
        pins = view("main_pb2")
        self.assertEqual(set(re.findall(r'\(pad "(P[12]\.\d+)"',pins)),
                         {f"P{row}.{n:02}" for row in (1,2) for n in range(1,37)})
        relays = view("main_selftest")
        self.assertIn("(start 60.0 50.0) (end 140.0 150.0)",relays)
        self.assertEqual(relays.count('Value" "34k 0.1%"'),20)
        self.assertEqual(relays.count('Value" "A-5W-K"'),8)
        self.assertEqual(relays.count('Value" "SS8050D"'),2)

    def test_bores_paths_and_uuids(self):
        for name, count in (("geolocator_remote", 1), ("geolocator", 4)):
            text = view(name)
            ids = re.findall(r'\(uuid "([^"]+)"', text)
            self.assertEqual(len(ids), len(set(ids)))
            self.assertEqual(text.count('geolocator_remote/Hood.step" (hide yes)'), count)
            parts = parse_footprints(text)
            centers = {(x, y) for ref, ((x, y, _), _) in parts.items() if ref.endswith("GEO1")}
            self.assertEqual(len(centers), count)
            for x, y in centers:
                self.assertIn(f"(gr_circle (center {x:g} {y:g}) (end {x+13:g} {y:g})", text)
                self.assertIn(f"(gr_rect (start {x-19.5} {y-37.5}) (end {x+19.5} {y+37.5})", text)
            for _, models in parts.values():
                for path, *_ in models:
                    self.assertTrue((ROOT / "3D_Assembly" / path).is_file(), path)

    def test_no_discrete_smd_on_remote_carriers(self):
        for name in ("geolocator_remote", "geolocator"):
            parts = parse_footprints(view(name))
            extra = [ref for ref, (_, models) in parts.items()
                     if (name == "geolocator_remote" or ref.startswith("REMOTE"))
                     and any("0805" in model[0] for model in models)]
            self.assertEqual(extra, [], name)

    def test_jack_apertures_and_indicator(self):
        parts = parse_footprints(view("geolocator_remote"))
        self.assertEqual(parts["J6"][0][:2], (50, 22.635))
        for ref, n in (("J6", 1), ("J2", 4)):
            path = parse_footprints(view("geolocator"))[ref][1][0][0] if n == 4 else parts[ref][1][0][0]
            step = (ROOT / "3D_Assembly" / path).read_text(encoding="ascii")
            self.assertGreaterEqual(step.count("MANIFOLD_SOLID_BREP("), 1 + 9 * n)
        for i, color in enumerate(("Blue", "Green", "Yellow", "Red")):
            led, resistor = parts[f"D{i+2}"], parts[f"R{i+9}"]
            self.assertTrue(led[1][0][0].endswith(f"/{color}.step"))
            self.assertAlmostEqual(led[0][0], 42.38 + i * 5.08)
            self.assertEqual(led[0][0], resistor[0][0])
            self.assertLess(resistor[0][1], led[0][1])
            self.assertGreater(resistor[1][0][1][2], 16.64)
