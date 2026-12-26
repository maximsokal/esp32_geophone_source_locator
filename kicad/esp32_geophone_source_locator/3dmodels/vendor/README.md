# Local original STEP models

Copy the three files into this directory under these exact names:

| Model | Filename | Download |
|---|---|---|
| Pololu_2808_LV | `Pololu_2808_LV.step` | [STEP](https://www.pololu.com/file/0J1308/mini-pushbutton-power-switch-with-reverse-voltage-protection.step) |
| PocketBeagle2_A1 | `PocketBeagle2_EVT.stp` | [STEP](https://raw.githubusercontent.com/beagleboard/pocketbeagle-2/main/design/old/pocketbeagle2_v03_21_EVT.stp) |
| ESP32_S3_DevKitC | `ESP32-S3-WROOM-1.STEP` | [STEP](https://raw.githubusercontent.com/espressif/kicad-libraries/main/3dmodels/espressif.3dshapes/ESP32-S3-WROOM-1.STEP) |

Close PCB Editor. From repository root:

```powershell
python kicad/esp32_geophone_source_locator/Tools/activate_vendor_models.py --require-all
```

Omit --require-all to activate only available files. --check previews; --reset restores fallback references. The script changes `Tools/validation/mechanical_catalog.kicad_pcb.in` and the three mechanical library footprints in `Libraries/Diploma_Footprints.pretty` only, not the electrical project PCB, electrical footprints or committed generated STEP files. Vendor files are ignored until redistribution permission is established. Do not commit local activation changes without the corresponding distribution decision.

PocketBeagle EVT is deliberately not A1. WROOM-1 is the RF module only, not the full DevKit. Pololu and EVT initial offsets are zero; WROOM starts at the published footprint transform plus approximate module location. Inspect alignment in 3D Viewer. Optional ignored alignment.json allows overrides in mm/degrees, e.g. {"Pololu_2808_LV":{"offset":[0,0,0],"rotate":[0,0,0]}}. Rerun activation after editing alignment.
