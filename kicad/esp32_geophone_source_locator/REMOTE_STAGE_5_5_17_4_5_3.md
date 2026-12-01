# Stage 5.5.17.4.5.3 — sensor endpoint mapping, approach routes and clamp candidate (partial)

CAD baseline `267d42c098a7352cc26603c53df810b281d1ed91`; observed main `ed0e37040441bbbcfd256580a75a4bae40c870e5` adds WebXR commits only (no KiCad file changes). No electrical PCB, existing preview or enclosure files modified. Native grill skills unavailable; manual review of pinned repository source and CAD API. Isolated CadQuery 2.8.0; no local user PC or CI.

## STEP endpoint audit

The exact original STEP Git blobs were read via the GitHub connector and named MANIFOLD_SOLID_BREP bodies traversed to referenced VERTEX_POINT coordinates. They are repository-generated mechanical approximations, not vendor CAD or measured hardware. 71 BMI, 258 BMP, 7 geophone named solids; 14 selected electrical pad labels matched by unique coordinates in the provisional footprint (STEP x = footprint x, STEP y = -footprint y, then the pinned spatial transform). BMI pads are faceted disks, diameter 1.65 mm, thickness 0.08 mm, no through holes modeled. BMP signal rings have 16 sectors each, inner/outer radii 0.42/0.78 mm, thickness 0.08 mm; rings 0 and 1 are mounting holes, not signals. GEO1 terminals are named positive/negative, 3 x 2.1 x 1.6 mm, centers at world x +/-5, y=0, top z=35.3 mm. R14 actual soldered placement/lead shapes unknown. `audit_remote_sensor_endpoints.py` is a fail-closed parser restricted to these pinned faceted STEP dialects. The independent remote traversal was performed on the actual source; the local compact numeric fixture records the extracted centers and bounds. Direct full source STEP download into the isolated container was blocked (GitHub DNS/raw download unavailable). The parser was tested locally against synthetic entity fixtures, not full source STEP imports; no claim of native source model import. `remote_sensor_endpoint_geometry.json` records exact source and footprint blob IDs, all group centers, dimensions and transformations.

## Wire approach geometry

Two finite searches: 3-D two-quarter-circle U candidates and a weighted rectilinear lattice with 3 mm native quarter-circle turns. Voxel search is candidate pruning only, every accepted candidate is checked via native swept solid intersection against prior models and obstacles. Reconstructed module pad/component bounds and support/hardware envelopes; actual prior terminal, replacement drop bodies, housing, and JL1/JL2 STEP blobs imported and checked against pinned hashes. The housing STEP from .4.4 is absent on main, available in the earlier verified archive. Exact JL wires, remaining old launch paths, 0.6 mm indicator guard and an assumed R14 keepout included. Source-end joins use geometric union with imported terminal copper/insulation (not resistance proof). New approach paths replace only their corresponding old launch segments. Do not overlay replaced old launch geometry. Selected approach coordinates stop 0.5 mm before BMI pads, at x=19.5 before BMP rear PCB, or z=36.1 at offset geophone terminal positions; not final solder joints or complete wires. No bare-wire/plated barrel/contact model invented. Four BMI endpoints remain unresolved by these finite searches; no claim of impossibility. Full 14 component wires not completed. Final selection requires 0.1 mm minimum inter-wire jacket gap, inherited provisional design margin, not physical manufacturing tolerance. Initial shortest 10-route result had 0.007063 mm clearance between JB1:1 and JB1:5; alternate grid route checked instead. See bundle report for final native results. XIAO and all component-side electrical connections remain unqualified.

## XIAO access and clamp

For 12 nominal rear pad centers in the earlier endpoint contract, nominal tool cylinder radius 0.5 mm/travel 2.9 mm intersects lower support `XIAO_lower_1` at JX1:8 GND and JX1:9 VBUS; other 10 pass. All 12 normal 6 mm approaches cross the inner wall. D11/D12 R16/R17 DNP population/continuity remain blocked, no electrical changes. Prewiring before insertion is an assembly candidate, not verified installation.

New wall-mounted split clamp candidate replaces old two-half guide; six separate 0.70 mm nominal installed grooves on 0.8 mm pitch; 3.4 mm length, 0.66 mm free groove diameter gives 0.02 mm nominal radial compression. 0.1 mm web is very thin and strength unverified. Base flange intended to be integrated into inner wall; 44.35 mm2 mating area. Two M2 screw and insert geometry envelopes, 1.5 mm thread engagement, 1.75 mm insert depth, 0.25 mm bottom reserve. First candidate failed screw-head intersection; bolt center spacing changed to 4.1 mm. Six valid bodies exported and reimported. Existing six launches only overlap 1.1 mm of guide length; downstream routes must extend through full guide. No wall modification, physical fastener selection, clamping/pullout force, fatigue, material or assembly motion qualification.

## Reproduction

From KiCad project directory, with CadQuery 2.8.0 and numpy. Use exact earlier housing STEP from the .4.4 archive if absent.

```sh
python audit_remote_sensor_endpoints.py --models 3dmodels/sensors
python -m unittest -v test_remote_sensor_approaches
python generate_remote_sensor_approaches.py --out /tmp/sensor-u
python search_remote_sensor_grid.py --out /tmp/sensor-grid
python generate_remote_xiao_clamp.py --out /tmp/sensor-clamp
python verify_remote_sensor_approach_bundle.py --u /tmp/sensor-u/remote_stage_5_5_17_4_5_3_report.json --grid /tmp/sensor-grid/remote_sensor_grid_approaches_report.json --out /tmp/sensor-bundle
```

11/11 new unit tests passed (0.455 s; first injected collision test incorrectly placed outside case, corrected). No full repository regression, DRC/ERC, populated assembly verification, physical continuity, or manufacturing release. CAD API: https://cadquery.readthedocs.io/en/latest/classreference.html. Do not fabricate or energize. Stage 5.5.17.4.5 remains open.

Final bundle: 10/14 approach paths, 20 source-side material interfaces, 45 selected wire pairs, 272 static obstacle bodies plus retained launch segments, zero positive overlaps; total centerline 285.303723 mm, minimum jacket gap 0.231976 mm. Four unresolved BMI wires JG1:1,4,5,6. 3 STEP exports/reimports (10 copper + 10 insulation + 6 clamp bodies). Clamp extra 324 hardware checks also clear. These are approach paths only, five JL wires remain the only complete geometric wires.
