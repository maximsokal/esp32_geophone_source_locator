# REMOTE Stage 5.5.17.3 — service-motion regression and partial candidate

Stage 5.5.17.2 proved static connectedness, not assembly motion. Its eight integrated upper seats intersect the straight vertical sweep of the 49 x 75 x 1.6 mm bare main PCB with a centered 26 mm aperture. This regression is consistent with the earlier Stage 5.5.14 removable-part sweep report. The common volume of the swept region with the fixed case is 40.1 mm3. Fusing the two front indicator lower bridges as well increases it to 49.2 mm3. Four existing main end stops can be integrated without adding swept common volume.

An experimental alternative case (not used by any assembly preview) contains the 81 case prisms, eight permanent main PCB seats and four end stops, with the eight upper seats and two bridges left out of the fixed case. Its bare-board sweep has zero common volume. It contains one connected valid solid, 183 planar faces and 29648.219884 mm3. The published STEP is a compact native planar boundary serialization, independently re-imported and checked for two-way Boolean equivalence to the native export. Do not replace the current case or delete the separate seats until the detachable support design and remaining retention geometry are resolved.

From the project directory with CadQuery 2.8.0:

```sh
python -m unittest -v test_verify_remote_main_service.py
python verify_remote_main_service.py --out /tmp/remote-stage17-3-service.json --candidate-step /tmp/remote-stage17-3-alternate.step
```

The second command is expected to exit 2 for the historical integrated case. It checks the actual historical STEP against a reconstructed recipe on a full checkout; any error blocks the gate. Both outputs must be fresh and outside the source directory. Seven tests passed in 3.515 s against a local reconstructed fixture whose recipe coordinate fingerprints and board outline match the pinned GitHub files. The published candidate is byte-identical to the locally imported compact STEP. Full repository checkout/import and actual published historical STEP re-import were not performed in this environment.

The two indicator rear posts are 4 mm from the nearest case surface. Their attachment and the eight upper-stop screw mounts are unresolved. The candidate is not a complete assembly or evidence of physical assembly: populated PCB, module and connector insertion, tolerances, harnesses, screws, tool access, alternative rotations and KiCad ERC/DRC remain unverified. No electrical PCB or existing preview changed. Do not fabricate or energize.
