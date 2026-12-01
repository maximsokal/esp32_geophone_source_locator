# REMOTE Stage 5.5.17.4.1 — terminal sleeve geometry candidate

Baseline dd6e4346a7d75f98347f532f129b7315ff861544. Existing generic header models have a 0.64 mm square pin projecting 6 mm beyond the 2.5 mm dielectric block. Existing female socket recipes specify a 0.85 mm square through cavity. The new isolated STEP uses the pin root as local Z=0, sleeve bottom Z=0.3 mm, sleeve top Z=5.7 mm. Nominal outer square 1.12 mm, rectangular through bore 0.68 x 0.76 mm, length 5.4 mm. This is a rigid clearance envelope with no spring beam, contact force, retention, plating or electrical continuity qualification, not a vendor terminal and not production ready. No claim of conducting mating is made. No electrical board or spatial preview changed.

The old 0.85 mm cavity fails the nominal fit screen; 1.24 mm proposed square cavity accommodates the maximum assumed outer width 1.14 mm with 0.10 mm total clearance. The existing 6 mm male projection also leaves no independent crimp chamber in the old 6 mm socket body. Redesign the housing and spring/retention geometry together before integration. Dimensions are assumed and must be replaced or checked against a selected part drawing and physical measurements.

Native CadQuery 2.8.0 / OpenCascade tests: 8/8 passed (1.084 s). Independent 128 corner combinations of outer size, two bore dimensions, pin width, sleeve length, offset and insertion depth gave zero common volume, engagement 5.35–5.45 mm, minimum wall 0.165 mm, total X clearance 0.02–0.06 mm, Y 0.10–0.14 mm. No rotational or full assembly tolerance analysis. A nominal pin offset of 0.015 mm is accepted; 0.03 mm rejected. Native STEP export/reimport and volume/solid validity checks passed. The isolated environment could not clone GitHub; no full repository regression, KiCad DRC/ERC or assembly audit. Do not fabricate or energize.

From the KiCad project directory with CadQuery 2.8.0:

```
python -m unittest -v test_remote_terminal_sleeve.py
python generate_remote_terminal_sleeve.py --out /tmp/remote-terminal-sleeve
```

Source geometry: `remote_stage_5_5_16_report.json`, `remote_stage_5_5_16_socket_recipes.json`, `3dmodels/connectors/REMOTE_Harness_1x2_P2p54_candidate.step`. Next: Stage 5.5.17.4.2, coordinated socket and contact redesign. Official API: https://cadquery.readthedocs.io/en/latest/importexport.html.
