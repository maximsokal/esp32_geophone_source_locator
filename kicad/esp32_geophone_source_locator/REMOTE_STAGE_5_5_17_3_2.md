# REMOTE Stage 5.5.17.3.2 — published native mounts and release blockers

The three original native OpenCascade STEP files from Stage 5.5.17.3.1 are now present under 3dmodels/mechanical. Their Git blob IDs exactly match the isolated native archive. No resampling or geometry change was made. REMOTE V6 and MAIN + four REMOTE V5 are active .kicad_pcb candidate previews (52 and 270 placements). All relative model paths resolve in the repository tree. Templates and earlier previews remain for comparison. Use the manifest in remote_stage_5_5_17_3_2_report.json for the current REMOTE; the historical verify_remote_cad.py CLI still defaults to its Stage 5.5.16 manifest.

Native CAD gate: 3 valid imports; 1 + 18 + 18 solids; three inter-placement Boolean checks and zero reported positive-volume intersections. This check does not import the entire populated assembly. The additional release verifier uses the exact published STEP blobs and checks 18 driver/head corridors against the case, selected existing hardware and connector envelopes. Nominal head envelope diameter 3.98 mm, height 2 mm, tool cylinder diameter 6 mm extending 22 mm outside the wall. All 18 selected corridors and heads passed; minimum head-to-other-new-head distance 1.024 mm. Actual tool handle and full assembly are unverified.

**Release blocked: electrical isolation.** The XIAO source board's U9.8 D7_RX castellated pad has zero distance to the actual XIAO_lower_0 bracket when the nominal 35 um copper annulus is clipped to the nominal board edge. The unclipped annulus intersects the bracket by 0.01394 mm3; this unclipped volume is not physical copper outside the board. Clipped common volume is zero, but zero distance still prevents a positive clearance claim. The screw itself is 0.965 mm away from that nominal pad. Do not rely on solder mask, or assume a metal bracket is isolated. Other source-derived copper AABB candidates remain to be resolved. BMI160 and BMP280 minimum distances are against approximate source pad envelopes, not a continuity or dielectric test. See the report for counts, transforms, and source blobs.

**Release blocked: thread specification.** M2 x 0.4 cut tap uses nominal 1.6 mm pilot hole; 2.2 mm enclosure hole is clearance. The current bracket STEP uses a 2 mm nominal thread envelope, not a manufacturing pilot or finished thread. 2 mm nominal engagement (5 pitches), 0.4 mm residual block depth; torque, tolerances, material, thread runout and pullout are not verified. Existing screw STEP head is 1.2 mm high; an ISO 4762 candidate uses nominal 2 mm head height and 1.5 mm hex key. The larger head envelope was checked without replacing the archived STEP. References: https://www.thurmer.com/special-sizes-faq/ and https://spmetalparts.com/products/bolts/socket-head-cap-bolts/.

From the KiCad project directory with CadQuery 2.8.0:

```sh
python -m unittest -v test_verify_remote_service_mounts_release.py
python verify_remote_service_mounts_release.py --out /tmp/remote-stage17-3-2-release.json
```

6/6 tests passed against the exact three archived STEP models, and the CLI intentionally exits 2. The verifier is pinned to the published geometry, and the source-derived counterexample is recorded rather than silently treated as a pass. Next: redesign XIAO contact supports with validated dielectric isolation, choose actual threaded fastener/retention material and tolerance, recheck all contact surfaces and fully populated motion, then proceed to terminal sleeves. No electrical board files changed. Do not fabricate or energize.
