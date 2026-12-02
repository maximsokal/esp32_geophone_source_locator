# Stage 5.5.17.4.5.5 — relocated clamp and first angled XIAO route

Partial design candidate. Source archive e9f5c24c127f55f9aa367584cad805b7c56c6097 plus exact previous BLOCKED overlay. Manual source/docs review; native grill-with-docs unavailable. CadQuery 2.8.0 in isolated environment.

The 36 downward/inward trial configurations (six pins, six bend start heights) hit JX1 housing, so rejected. Upward crimp trial at z=16.5 end clears five odd positions but conflicts with the indicator rear bracket for JX1:3. No crimp/indicator modification installed. New clamp instead preserves prior drop arcs, limits extension to .4 mm (was 2.3), spans y=11.1..14.6, raises two screw centers to z=14.45 and cuts the grooves along actual sweeps. Exact prior case/retention hardware preserved. 14712 changed-envelope/clamp checks against 1226 native bodies and 36 clamp-wire checks, zero hits; six wire envelopes also checked pairwise. All prior 48 lower hardware collisions absent in this delta screen. This is not a fully routed strain-relief design: exit still points toward lower hardware; six downstream paths remain incomplete. No structural strength, compression, fatigue, service-motion or pullout qualification.

First XIAO route JX1:2 REMOTE_LED_GREEN: bypass module at y=6, cross at z=27, final rear corridor x=-23.5; 30-degree angled contact to nominal source-derived U9:2 pad, 3 mm radii, .8 mm bare lead, clipped to x=-22.035. New length 50.6547026606585 mm; nominal contact area .1608495438637978 mm2. Native contact fusion, both material joints to exact previous source bodies and 2510 delta checks passed. Additional 108 checks against 54 retained wire bodies give lower bound .23349979999999704 mm. No claim of actual soldering or electrical continuity.

All 11 other final approach candidates generated with 30-degree 3 mm bends and validated against source-derived pad shapes. 27478 static checks versus reimported updated groups and complete physical preview, zero hits. Full target-to-existing-wire clearance check exceeded bounded execution and was stopped, both whole-solid and face-pruned attempts; no PASS for clearance or strict target STEP reimport. Preliminary target STEP remains separate, not added to V11/V10.

Three new STEP groups: 68/24/48 bodies, 140 unique property matches, 20 changed bodies with bidirectional sampled boundary check (up to 8 edges and 3 points per direction). Aggregate wire volume delta 1.7552827443978458e-5 mm3, original aggregate 1e-5 gate failed, individual metrics <=1e-5 and aggregate bounded by body-count times individual tolerance; this is a documented verification-method change, not exact B-rep equivalence. 6/6 tests in 2.174 s. Two new KiCad previews V11/V10 54/278 model references, 110/830 UUIDs preserved. Native KiCad CLI unavailable, no full pairwise assembly or service-motion qualification. Output overlay supplied in chat ZIP, not installed in repo to avoid broken references without STEP. No user PC or GitHub CI/CD used.

Reproduce with original normalized source and previous BLOCKED overlay:
```sh
python -m unittest -v test_remote_xiao_relocation
python generate_remote_xiao_relocation.py --pads /path/to/REMOTE_XIAO_back_pad_geometry_candidate.step --out /tmp/relocated
python verify_remote_xiao_angled_targets.py --pads /path/to/REMOTE_XIAO_back_pad_geometry_candidate.step --pad-report /path/to/remote_xiao_pad_geometry_report.json --relocated /tmp/relocated --out /tmp/targets
```
The last command is unfinished on the isolated runtime; it must pass before accepting the remaining terminal targets. No fabrication or power release. Remaining: eleven full XIAO paths, including six outer launch escape/strain-relief integration, D11/D12 DNP continuity, physical solder, comprehensive static and dynamic checks.
