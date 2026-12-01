# REMOTE Stage 5.5.17.3.3 — insulated service mount candidate

This revision replaces the prior three service STEP groups with four native groups: one case, 18 dielectric brackets, 18 custom captive square metal inserts and 18 M2 hex socket screw models. Candidate material is unfilled PEEK and brass; material grade, supplier, machining, tolerance and strength are not qualified. The inserts load from the wall side into a 3.1 x 3.1 x 2.1 mm pocket and are trapped by the wall during assembly. They are separate 3 x 3 x 2 mm solids with a nominal 2 mm thread envelope, not modeled helical threads. Manufacturing intent: 1.6 mm tap pilot, M2x0.4 through thread; the screw is M2x4, head 3.8 x 2 mm, hex recess 1.55 mm across flats and 1.1 mm deep. Nominal dielectric side wall 0.45 mm, back wall 0.3 mm, screw tip clearance 0.1 mm. Reference: https://www.fasten.it/en/search/suppliers/102 and https://mlc.org.uk/guides/m2-screw-dimensions .

XIAO lower 0 seat moved to a gap between castellated pads while retaining its original screw center. Lower 1 seat moved onto the straight board outline; the screw axis moved 4.92 mm and the old wall hole is closed. Native nominal D7/RX dielectric clearance 0.4285 mm, nearest metal clearance 0.965 mm, zero positive-volume interference. Straight substrate support contact areas are only 0.17 and 0.16 mm2, so strength remains a release blocker.

The source copper broad-phase was independently computed using the exact pinned MAIN/indicator/XIAO PCB files and approximate BMI/BMP pad STEP bounds. It excludes internal layers, unmodeled zones/arcs/custom pad details, solder protrusion and tolerance. Three unclipped XIAO AABB pairs within 0.25 mm disappeared when clipped to the nominal board bounding extent; they are not all exact copper geometries. The saved fixture records source blob IDs, counts and conservative lower bounds. The generator validates source hashes on a full checkout and consumes this screening evidence; it does not regenerate the source broad-phase. The native D7/RX counterexample and support contact tests are reproduced independently in the generator.

Four native exports were round-tripped and checked by the Stage 5.5.17.1 gate; 1485 solid pair checks, 18 selected driver corridors, 18 screw sweeps and earlier envelope motion passed. The isolated tests used the native alternate STEP from the previous slice, previously verified equivalent to the compact committed alternate, not the exact committed byte stream. 8/8 tests passed in 8.685 s. All published new native STEP and script blobs are byte-identical to the checked outputs. REMOTE V7 (53 placements) and MAIN + four REMOTE V6 (274 placements) now reference the new groups; all relative model paths exist, UUIDs are unique. Earlier previews are preserved. The new manifest is in remote_stage_5_5_17_3_3_report.json.

From the KiCad project directory with CadQuery 2.8.0:

```sh
python -m unittest -v test_insulated_service_mounts.py
python generate_insulated_service_mounts.py --out /tmp/remote-stage17-3-3
```

The full-checkout CLI was not executed in the isolated container. The old Stage 5.5.17.3.2 release verifier is deliberately historical, pinned to its old models. This new candidate remains blocked for manufacturing and power: real insulation and solder geometry, seat strength, material grade, actual threaded inserts and screw tolerances, tool/connector access in full assembly, populated board removal and full native import/DRC/ERC are unresolved. Do not fabricate or energize.
