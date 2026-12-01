# REMOTE Stage 5.5.17.3.1 — detachable service brackets

Candidate: 8 lower seats, 8 upper stops, 2 rear indicator cantilevers and 18 nominal M2x4 fasteners. The rear posts no longer reach the main PCB. Two old front bridges are replaced by direct front-wall attachment. Four main-board end stops remain integral with the alternate case. New 2.2 mm clearance bores traverse 2 mm wall thickness. Mount blocks use nominal 2 mm thread-envelope bores, not manufacturing tap geometry. XIAO upper screw center moved 0.6 mm after a screen against the prior corner boss. Insulate metal contact surfaces and verify actual materials, screw and tapping details before fabrication.

Native tests (CadQuery 2.8.0) used the locally retained native alternate case from the previous slice. Eight tests passed; the existing CAD gate with matching source blob imported the three new groups (1 + 18 + 18 solids) without positive-volume collisions. Selected static envelopes, selected cable route, 4 module/indicator envelope sweeps, 18 bracket sweeps, 18 screw axial sweeps and bare board vertical sweep passed. This is not a complete assembly motion proof.

The actual previous repository preview files were transformed and checked for counts, UUID uniqueness and presence of all unchanged model paths. New previews are deliberately committed as .kicad_pcb.in templates, not active files, because the three native STEP files could not be transferred directly from the isolated container to GitHub. Full-checkout generation copies all existing model paths and generates the three new STEP groups in a separate output directory. It compares the transformed previews byte-for-byte with the templates and rejects missing paths. Existing active previews and electrical PCBs are unchanged.

From this project directory in a disposable complete checkout with CadQuery 2.8.0:

```sh
python -m unittest -v test_service_mounts.py
python generate_service_mounts.py --out /tmp/remote-service-stage-17-3-1
```

The generator requires a fresh directory outside the source. On success, open the generated REMOTE V6 and MAIN + four REMOTE V5 PCB files there. This full-checkout CLI was not executed in the isolated container. The three locally exported STEP files are provided separately with the chat result.

Motion assumptions: disconnect harnesses and remove lid/corner bosses; remove new fasteners and upper brackets, remove module and indicator envelopes, remove lower brackets/rear supports, remove existing main-board stops, extract bare main board. Tool access, actual populated board, electrical insulation, full harness, thread design, manufacturing and full native KiCad verification remain open. Do not fabricate or energize.
