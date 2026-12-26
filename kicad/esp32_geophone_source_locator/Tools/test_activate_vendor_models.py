import shutil
import tempfile
import unittest
from pathlib import Path
from activate_vendor_models import ROOT, BOARD, REGISTRY, activate, local_model_paths, read_registry, spans, expected_paths

class VendorActivationTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.items = read_registry(ROOT)
        self.files = [BOARD, REGISTRY] + [f"Libraries/Diploma_Footprints.pretty/{i['id']}.kicad_mod" for i in self.items] + [i["fallback"] for i in self.items] + [i["base"] for i in self.items if "base" in i]
        for name in self.files:
            dst = self.root / name
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, dst)
        self.original = self.snapshot()

    def tearDown(self):
        self.temp.cleanup()

    def snapshot(self):
        return {name: (self.root/name).read_bytes() for name in self.files}

    def provide(self, item):
        # Known-good generated fixtures, not claimed to be original vendor files.
        dst = self.root / item["file"]
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(self.root / item["fallback"], dst)

    def test_missing_keeps_fallback(self):
        self.assertTrue(all(x == "fallback" for x in activate(self.root).values()))
        self.assertEqual(self.original, self.snapshot())
        with self.assertRaises(ValueError):
            activate(self.root, require_all=True)

    def test_partial_preview_and_reset(self):
        self.provide(self.items[0])
        self.assertEqual("vendor", activate(self.root, check=True)[self.items[0]["id"]])
        self.assertEqual(self.original, self.snapshot())
        activate(self.root)
        activate(self.root, reset=True)
        self.assertEqual(self.original, self.snapshot())

    def test_all_and_idempotence(self):
        for i in self.items:
            self.provide(i)
        self.assertTrue(all(x == "vendor" for x in activate(self.root, require_all=True).values()))
        board = (self.root/BOARD).read_text()
        for i in self.items:
            expected = expected_paths(i, True)
            lib = (self.root/"Libraries/Diploma_Footprints.pretty"/(i["id"]+".kicad_mod")).read_text()
            self.assertEqual(expected, local_model_paths(lib))
            fps = [board[s:e] for s,e in spans(board) if board[s:e].startswith('(footprint "Diploma_Footprints:'+i["id"]+'"')]
            self.assertTrue(fps)
            self.assertTrue(all(local_model_paths(f) == expected for f in fps))
        active = self.snapshot()
        activate(self.root, require_all=True)
        self.assertEqual(active, self.snapshot())
        activate(self.root, reset=True)
        self.assertEqual(self.original, self.snapshot())

    def test_electrical_board_is_not_touched(self):
        electrical = self.root / "esp32_geophone_source_locator.kicad_pcb"
        sentinel = b'(kicad_pcb (version 20260206) (generator "test"))\n'
        electrical.write_bytes(sentinel)
        self.assertNotEqual(electrical.name, BOARD)
        for item in self.items:
            self.provide(item)
        activate(self.root, check=True, require_all=True)
        self.assertEqual(sentinel, electrical.read_bytes())
        activate(self.root, require_all=True)
        self.assertEqual(sentinel, electrical.read_bytes())
        activate(self.root, reset=True)
        self.assertEqual(sentinel, electrical.read_bytes())
        self.assertEqual(self.original, self.snapshot())

    def test_corrupt_input_does_not_mutate(self):
        self.provide(self.items[0])
        self.provide(self.items[1])
        (self.root/self.items[1]["file"]).write_bytes(b"<html>not a model</html>")
        with self.assertRaises(ValueError):
            activate(self.root)
        self.assertEqual(self.original, self.snapshot())

if __name__ == "__main__":
    unittest.main()
