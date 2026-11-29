# MAIN front-panel mechanical review

Date: 2026-11-29. Reviewed main: `0919ea13f829554ae257954316a32a48800d66a6`. Scope: Stage 5/6, mechanical study only; no fabrication or source-board change. Related [#48](https://github.com/maximsokal/esp32_geophone_source_locator/issues/48), [#51](https://github.com/maximsokal/esp32_geophone_source_locator/issues/51).

## Reproduced source evidence

- `mechanical_fit_contract.json`: panel reference plane Z=18 mm, U24 model Z offset +5.22, U306 +4, SW13 0. Panel has candidate window/holes but no actual plate thickness or solid. The proposed TFT window is [29.4,41.8,73.6,100.4] mm.
- `mechanical_fit_preview.kicad_pcb`: U24 at (51.5,76), U306 at (51.5,141.5), SW13 at (23,170.5), D201..203 at (16.73,35/43/51) and model Z offset 0. These are separate mechanical objects, not proof of installed hardware.
- `model_recipes.json`: U24 LCD_panel bounds local [-25,-32.6,25,36.6], Z=10.48..12.78; thus in PCB XY [26.5,39.4,76.5,108.6] and Z=15.70..18.00 (KiCad Y inversion). Active-area opening is smaller than the LCD body. U306 cap top Z=16 +4 =20; cap travel and actual panel stack unverified. SW13 candidate thread Z=2..16, flange Z=16..18, actuator Z=18..24. Thread radius 6, flange radius 7.5, actuator radius 4.5. Candidate switch SKU is not physically verified.
- `3dmodels/passives/LED_D5_candidate.step`: actual STEP point/vertex Z extent -2.5..11.6; model offset 0. Exact physical LED protrusion and light-pipe strategy unknown.
- `test_mechanical_fit_preview.py` checks 171 padless preview instances, battery pose, open base and allowed connector-status enum; it does not reconstruct the panel or recompute fit.

## Reproducible study results

Executed isolated Python, CadQuery 2.8.0, OCP 7.9.3.1. Reconstructed box/cylinder proxies from the above source geometry; **not** a full original STEP import. Assumed a flat 2 mm panel, XY [10,18,90,185], cutting the candidate display window and 12 mm switch bore. Compare two interpretations of the ambiguous reference plane. Other panel openings, mounting holes, nut and keycap travel are not modeled in this experiment; volume claims are specific to the LCD/flange/actuator.

| Metric | Plate Z=16..18 | Plate Z=18..20 |
|---|---:|---:|
| LCD solid overlap (mm³) | 1739.760000 | 0 |
| Switch flange overlap (mm³) | 127.234502 | 0 |
| Switch actuator overlap (mm³) | 0 | 0 |
| Thread axial engagement through plate (mm) | 0 | 0 |
| LED top below exterior (mm) | 6.4 | 8.4 |
| Keycap top above exterior (mm) | 2 | 0 |
| Cut plate CAD solid valid | yes | yes |

Two assertion groups passed. A passing proxy calculation is not a passing panel design. A recessed LED may intentionally use a light pipe; no light pipe is modeled. The flange must seat on the intended outside face and actual thread/nut engagement must be measured, not inferred from actuator visibility. The candidate bore alone is insufficient.

### Reproduction (requires cadquery)

```python
import cadquery as cq
import math

def box(x1,y1,z1,x2,y2,z2):
    return cq.Solid.makeBox(x2-x1,y2-y1,z2-z1,cq.Vector(x1,y1,z1))

def cyl(x,y,z,r,h):
    return cq.Solid.makeCylinder(r,h,cq.Vector(x,y,z))

lcd = box(26.5,39.4,15.7,76.5,108.6,18)
window = box(29.4,41.8,14,73.6,100.4,22)
flange = cyl(23,170.5,16,7.5,2)
actuator = cyl(23,170.5,18,4.5,6)
bore = cyl(23,170.5,14,6,10)
for z in (16,18):
    slab = box(10,18,z,90,185,z+2).cut(window).cut(bore)
    assert slab.isValid()
    assert slab.intersect(actuator).Volume() < 1e-8
    if z == 16:
        assert abs(slab.intersect(lcd).Volume()-1739.76) < 1e-5
        assert abs(slab.intersect(flange).Volume()-math.pi*(7.5**2-6**2)*2) < 1e-5
    else:
        assert slab.intersect(lcd).Volume() < 1e-8
        assert slab.intersect(flange).Volume() < 1e-8
    assert max(0,min(z+2,16)-max(z,2)) == 0
    print(z, z+2, z+2-11.6, 20-(z+2))
```

## Proposed implementation slice (review only)

1. Define inside/outside panel Z, actual thickness, screen recessed/flush design and optical aperture. Separate LCD body clearance/pocket from active-area visibility. Do not enlarge the optical window merely to erase an interference.
2. Define actual switch flange seat, thread/nut engagement, terminals and installation path. Use measured SKU geometry.
3. Define direct LED bezel or light pipe, including mounting and optical path. Define keypad cap travel, finger clearance and return positions. Keep existing panel XY positions unless new fit evidence requires changes.
4. Generate a separate mechanical panel study solid and clearance report from a single contract; preserve schematic, electrical board, pads, nets and UUIDs. Use per-model KiCad transforms, not guessed offsets. Legacy/current assembly retains U303 until #51 gates; proposed final A1 excludes it and reserves native PB2 microSD access.
5. Add RED/GREEN tests to `test_mechanical_fit_preview.py` or a dedicated geometric test: LCD body vs window, plate inside/outside ambiguity, flange/nut seating, LED optical path, released/pressed cap sweep, mounting bosses, stale contract, missing STEP, rotated/mirrored model, and unchanged electrical board. Tests must fail on missing physical evidence or report it as unverified, never call a proxy result fabrication-ready.
6. Require actual MAIN enclosure dimensions, measured component poses and native KiCad 10 3D/export/ERC/DRC before physical release; independently verify REMOTE clearances and connector access.

No approved physical plate thickness, button SKU, light pipe, screen recess or tolerances yet. The 2 mm slab is an audit assumption, not an approved manufacturing instruction. Native kicad-cli unavailable in the current isolated environment; direct git transport fails DNS, GitHub API available. Original STEP assembly boolean/physical validation not executed. Standalone grill skills are not exposed by the current runtime; prior upstream skill instructions were reviewed manually, but this is not a completed grill-with-docs invocation. This document records evidence and a proposed slice only, not implementation approval.
