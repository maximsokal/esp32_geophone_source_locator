# REMOTE Stage 5.5.16 CAD gate

Requirements: Python with CadQuery 2.8.0 / OpenCascade, Node.js, and the complete repository checkout. From this directory:

```sh
node generate_remote_stage_5_5_16_models.mjs --check
python -m unittest test_verify_remote_cad.py
python verify_remote_cad.py --out /tmp/remote-stage16-cad-report.json
```

Use a fresh report path outside the source directory. The verifier imports each of the 53 STEP placements, checks solid validity, applies the assembly manifest transforms and calculates positive common volumes for overlapping bounding boxes. Any import error or positive-volume intersection blocks the result. No intentional-overlap exemptions are implicit. Review each collision and compound self-overlap separately. Geometry screen PASS is not fabrication approval. Run the independent electrical gate in REMOTE_NATIVE_GATE.md before actual PCB export.

The five remote_assembly_step_*_candidate.kicad_pcb files illustrate successive model groups, not a motion-proven assembly sequence. The full enclosure and mechanical parts are still experimental. Twelve fastener cases were independently reconstructed with CadQuery in the isolated container; all had valid single-solid lugs and zero positive common volume with nominal nuts and screw shafts. Five equivalent synthetic CAD gate checks ran locally (separation, touching, 4 mm³ overlap, missing model and duplicate reference). Full repository STEP import was not executed because the container cannot resolve GitHub. No physical testing or KiCad native DRC/ERC. Do not fabricate or energize.
