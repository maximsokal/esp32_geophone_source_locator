# REMOTE Stage 5.5.16 CAD gate

Requirements: Python with CadQuery 2.8.0 / OpenCascade, Node.js, and the complete repository checkout. From this directory:

```sh
node generate_remote_stage_5_5_16_models.mjs --check
python -m unittest test_verify_remote_cad.py
python verify_remote_cad.py --out /tmp/remote-stage16-cad-report.json
```

Use a fresh report path outside the source directory. The verifier imports each of the 53 STEP placements, checks solid validity, applies the assembly manifest transforms and calculates positive common volumes for overlapping bounding boxes. Any import error or positive-volume intersection blocks the result. No intentional-overlap exemptions are implicit. Stage 5.5.17.1 also checks pairs of solids within each imported placement. Review every reported collision; the separate internalPositiveVolumeIntersections array records the placement reference, STEP path, zero-based solid indices and common volume. nativeInternalPairChecks counts the internal Boolean checks. Both internal collisions and Boolean errors block the gate. The screening thresholds are 1e-7 mm bounding-box overlap and 1e-6 mm3 common volume; contact without positive volume is allowed. This is not a connectedness or minimum-clearance check. Geometry screen PASS is not fabrication approval. Run the independent electrical gate in REMOTE_NATIVE_GATE.md before actual PCB export.

The five remote_assembly_step_*_candidate.kicad_pcb files illustrate successive model groups, not a motion-proven assembly sequence. The full enclosure and mechanical parts are still experimental. Twelve fastener cases were independently reconstructed with CadQuery in the isolated container; all had valid single-solid lugs and zero positive common volume with nominal nuts and screw shafts. Five equivalent synthetic CAD gate checks ran locally (separation, touching, 4 mm³ overlap, missing model and duplicate reference). Full repository STEP import was not executed because the container cannot resolve GitHub. No physical testing or KiCad native DRC/ERC. Do not fabricate or energize.

Stage 5.5.17.1 verification: the persisted unittest suite ran in an isolated environment with CadQuery 2.8.0: 13/13 passed, including internal separated, touching, gapped, partially overlapping (4 mm3), coincident (8 mm3), small-overlap (0.004 mm3), simulated Boolean failure and CLI exit 2 cases. Full repository import is still not run. No mechanical or electrical geometry changed in this slice.
