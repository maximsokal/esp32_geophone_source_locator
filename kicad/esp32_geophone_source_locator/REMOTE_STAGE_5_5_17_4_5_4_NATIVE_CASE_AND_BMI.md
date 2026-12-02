# Stage 5.5.17.4.5.4 — native case and BMI route candidate progress

Source archive: e9f5c24c127f55f9aa367584cad805b7c56c6097, SHA-256 35e7c82693d46c28592411ad2e342116e5a1107421ecfc243182a89d3ca142f2, 455 ZIP entries including 141 STEP models. The user explicitly supplied the ZIP prepared from the local tracked source. Windows archive line endings were normalized in the isolated environment; 11/11 pinned prior STEP blobs and the case blob matched the source. CadQuery 2.8.0. No changes on the user PC, no CI.

## Actual case revision

Pin the original full case and four 18-body hardware groups; uniquely match the original lower_1 bracket/insert/screw/washer by native common volume and bounds. All four matched index 1. Fill the original hole at y=26.28 and cut the new hole at y=31.2, retaining z=19, 2.2 mm diameter and the original 0.96 mm2 seat area. Exact native case volume unchanged at 29511.372108009593 mm3, old hole filled 7.602654221687296 mm3, new hole remaining material volume 0. Check the common volume of the original and revised case to constrain the delta to the two holes.

6735 selected positive-volume screens against 1345 unchanged bodies and the revised case, zero hits; external driver corridor zero hits. Minimum short-tool gap to the revised mount 0.862 mm. All 73 individual STEP bodies pass the sampled boundary/area/volume/centroid/bounds reimport gate. V9 REMOTE and V8 full previews preserve 54/278 placements and 110/830 UUIDs; change only the five model paths (5/20 references). Existing previews are not overwritten. All referenced models exist in the source plus generated output. Generated STEP/PCB files are in the conversation ZIP; only generator, fixture, tests and report are committed here, to avoid broken model links in the repository. No native KiCad executable available; preview checks are textual/manifest checks, not a KiCad render or electrical DRC.

5/5 focused tests in 11.465 s (second run after adding manifest SHA and cross-platform POSIX model paths), py_compile PASS; original 15/15 sensor/grid tests in 2.979 s. Generated results from the first run and same preview routine, verified on actual source. Reproduce in a complete normalized checkout with CadQuery 2.8.0:
```sh
python -m unittest -v test_remote_case_xiao_revision
python generate_remote_case_xiao_revision.py --out /tmp/remote-case-xiao-revision
```
The output is an overlay of generated STEP models and two new KiCad previews, relative to the original KiCad project directory.

## BMI extra approaches

The prior scalar lattice search was too slow and stopped after more than two minutes on JG1:1. A diagnostic numba-accelerated lattice search retained the ten previous routes and unresolved launch envelopes, imported 150 previous STEP bodies and 1091 solids from 50 v8 preview placements (case checked separately, superseded old visual harness/socket/stub models omitted). 3 mm minimum arc radius, native swept-solid intersection, source copper and insulation interface checks and 0.1 mm wire-pair gap gates retained. Accepted JG1:4 SAO 52.50388980384689 mm; JG1:5 SCL 57.2515008234622 mm; JG1:6 SDA 57.31911184307751 mm to approach end. Three route geometries committed as remote_bmi_native_route_candidates.json blob d0e5c7ebb88fc831a58fc8a843bcb1ee2cba4f67. Diagnostic scripts and exact results supplied in the verification ZIP. No new production dependency. JG1:1 3V3 remained blocked; forward 1 mm grid exhausted 342980 nodes, 0.5 mm grid hit 2000000-node limit, reverse expanded-region search exhausted 19/35 nodes. This is not proof of geometric impossibility. 13/14 sensor approach paths now have candidates. No full system qualification; preserve the previous ten as-is.

Manual review of the actual sources, CAD tests and existing project docs; native grill-with-docs unavailable. Remaining: JG1:1, full source-body replacement and integrated harness, 12 XIAO routes, case+wire preview integration, actual solder joints/D11-D12 continuity, native full assembly pairwise and installation-motion check. Do not release for fabrication.
