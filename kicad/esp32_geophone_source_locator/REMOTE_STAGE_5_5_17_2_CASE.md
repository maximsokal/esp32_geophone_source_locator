# REMOTE Stage 5.5.17.2 — integrated permanent seats

The case and 16 permanent seats from the pinned Stage 5.5.16 recipe are now one connected CAD solid. The committed STEP is a compact serialization of the native planar boundary, not a tessellation or overlapping set of prisms. The published blob matches the locally re-imported STEP byte-for-byte. The native exporter independently produced an equivalent STEP; both directional Boolean differences were zero. All 97 source prisms were retained, with no positive-volume addition outside their union. The enclosure base bounds are 54 x 80 x 44 mm (lid not included).

From the project directory with CadQuery 2.8.0:

```sh
python generate_remote_stage_5_5_17_2_case.py --check
python generate_remote_stage_5_5_17_2_case.py --out /tmp/remote-stage17-2-native.step
```

The check independently fuses the pinned recipe, requires a valid single solid, verifies source coverage and two-way Boolean equivalence, then invokes the Stage 5.5.17.1 CAD audit on the integrated case. The export requires a fresh STEP path outside the source directory. The native STEP may differ in bytes from the compact published boundary serialization.

New previews: REMOTE V5 (51 placements), MAIN + four REMOTE V4 (266 placements). Removed only the duplicate separate seat carriers, preserving the other placements. Historical previews and assembly-step snapshots remain unchanged. The Stage 5.5.16 CLI still defaults to its historical manifest; use the new report's preview.models with audit() for the newer REMOTE, with the full checkout.

The current CAD pass is for the case alone (one placement, no pair checks). Full assembly import, physical motion, tool access, retaining stops, fastener strength, printing, and native KiCad verification are not complete. No fabrication or power authorization.
