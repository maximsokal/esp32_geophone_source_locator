# Stage 5.5.17.4.5.5 — XIAO escape and corrected terminal targets

Source archive e9f5c24c127f55f9aa367584cad805b7c56c6097 and exact prior V11 overlay. CadQuery 2.8.0, isolated environment. Native grill-with-docs unavailable; actual source and archive manually reviewed. No user PC or CI used.

## Verified target correction

The formerly unfinished clearance gate found one violation among 1716 material-level checks: JX1:12 envelope versus wires:32 (JX1:2 jacket), lower bound .01961515866728873 mm. Move only JX1:12 corridor from x=-23.5 to -24.1; start z=30.476532494923102, retain 30-degree approach, 3 mm radii and .8 mm bare lead. Native pad contact area .1608495438637978 mm2. Cache native solid/face bounding boxes and compute exact face distances only for pairs whose bound is below .1 mm. Positive common volume must fail even for containment. Pin the exact three V11 partial assembly STEP blobs. Full rerun: 27478 native static checks, zero hits; 55 target pairs and 1496 existing wire pairs; minimum lower bounds 1.45925921824225 and .162299799999996 mm; six exact face distance evaluations. 22/22 individual strict STEP roundtrip matches. Target STEP blob caef67a8bd55682404fd183fc5aebb4927a727a4. Eight relocation tests passed (2.080 s), including containment and corrected corridor regressions. This verifies final approaches, not new complete source-to-pad routes.

## Lower corridor escape experiment

Direct exit at y=11.1: all 144 tested radius-3 quarter-turn directions (24 azimuths per six odd wires) fail native collision screen against V11. Earlier U-turn experiment replaces six old lower paths and clamp only in diagnostic obstacle set, retains actual source crimp bodies and unchanged case retention. 360 candidate combinations (10 azimuths, six lead lengths, six pins); 114 pass individually. 66 have a clear straight continuation up to z=16.3. Conservative centerline sample lower bound subtracts .1 mm combined sampling error and .7 mm combined insulation radii. Exhaustive finite candidate compatibility search of 5256 pairs selects three U-turn-only candidates (JG designation not used: JX1:3,5,11); minimum certified-by-sampling lower bound .5309989965384438 mm, native selected pair overlap checks and six source-to-material joints passed. Six STEP bodies pass strict individual roundtrip. Candidate blob da9cac08f563adbb6ab44a7b9922dd7cd8eda4b0. No six-wire solution established within this tested finite set, no impossibility proof. Do not install a subset alongside the old lower runs. New reusable selected-upturn generator geometry tests 3/3 passed; its independent full CLI replay was stopped before completion. Exact native diagnostic results and logs are in the chat ZIP.

## Remaining full path search

Search-only tessellated occupancy and 1/.5 mm directional lattice with native final verification. JX1:6 finite search exhausts 6/10 states. JX1:4 candidate found at 1 mm, 25671 states, 55.88425859257904 mm new length. Native collision/gap screen and both material joins passed, but exported copper centroid error 1.3377567593060837e-5 mm exceeds 1e-5; adaptive integration did not fix it. Move residual .001698 mm straight into earlier vertical segment, remove tiny final line. All 14 segmented native collision/gap checks passed, pad area and source joins passed, but centroid error 1.3875322553303144e-5 mm still exceeds gate. Do not install either version. Other even full path searches not run after roundtrip failure. Both blocked STEP variants and search geometry retained in ZIP for further debugging. No relaxed acceptance thresholds.

## Reproduce

Use original normalized archive and prior BLOCKED/V11 overlays, then apply updated scripts. Run:
```sh
python -m unittest -v test_remote_xiao_relocation test_remote_xiao_upturn_candidates
python verify_remote_xiao_angled_targets.py --pads /path/to/REMOTE_XIAO_back_pad_geometry_candidate.step --pad-report /path/to/remote_xiao_pad_geometry_report.json --relocated 3dmodels/mechanical --out /tmp/targets-new
```
Diagnostic scripts assume /tmp/cadnext and exact overlay data; not turnkey standalone tools. No actual KiCad assembly change, no clamp strength or installation-motion qualification. V11/V10 remain unchanged. Complete nominal XIAO route candidates still 1/12; full qualified wires 0/26. Remaining work: simultaneous six-wire escape layout and corresponding strain relief, eleven complete source-to-pad paths, native full assembly static/dynamic verification, D11/D12 electrical continuity, actual solder and physical tests. No fabrication release.
