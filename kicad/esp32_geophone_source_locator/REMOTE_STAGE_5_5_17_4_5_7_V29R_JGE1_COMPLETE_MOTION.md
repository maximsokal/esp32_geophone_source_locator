# Stage 5.5.17.4.5.7 — V29R complete nominal JGE1 motion checkpoint

Source: REMOTE_V28R_continuous_release_checkpoint.zip SHA256 297a3cbf45ec11cffd8aaa1813c30027afec25f2b6cb110816ff5ecee73bccf4, 1163 entries, CRC pass. Actual source archive, fixture, scripts, installed CadQuery 2.8.0 API and official CadQuery class reference reviewed manually; native grill-with-docs unavailable. Isolated VM; no user PC or GitHub CI.

## Complete moving wires

V27R/V28R modeled the U extensions above the z=16.1 mm launch plane, omitting the four short launch prefixes inside the connector. Extracted actual copper and insulation prefixes from final wire STEP blob 134002d2fc11e28b8c8c9fbc6f7548de02c49742. Copper prefix volumes .10455220351146809 mm3 each; jacket prefixes .20700582313033644 mm3 each. Prefixes move rigidly with the plug and join the inextensible U extensions. Initial volume, bounds and 38 restricted analytic face signatures match. Both copper models still fail the historical generic boundary-distance check at periodic cylindrical seam samples (reported .2 mm; diagnostic maximum .22627416997969516 mm), and coincident Boolean cuts return inconsistent volumes. Independent restricted cylinder/plane/torus comparison matches to approximately 1e-7, but does not establish general BRep identity; retain negative evidence and do not silently relax the original tolerance.

Actual socket group blob 82f145ea46b4abde766fe95738faa10635bcd817 and hardware group blob c0be9ad7bd486b03c6c51ee0f2cd8ca272d73dd3. Six connector pieces matched pinned scene bounds. All 24 prefix-vs-connector nominal positive-volume tests and 48 full-wire vs connector tests at initial and 6.1-mm end positions pass. In the connector frame the U extensions remain above the launch plane and all prefixes maintain their relative poses. Experimental 10-body STEP at 6.1 mm passed 10/10 native roundtrip, blob b522387f39f4758f14882c22cf39ffc765cb618e.

## Continuous rigid release and final mating separation

Continuous 0..6.1-mm translation screen against the pinned V28 scene (1267 bodies, updated case and six ring bounds), 12280 swept AABB comparisons, 17 near pairs. Ten conservative whole swept-box screens against actual case, 28 mating-interface envelope screens across seven near pairs, zero positive overlaps or unresolved tests. Exact initial solid plus extrusions of non-tangent planar faces, tangent vertical cylindrical faces contribute no swept volume, unsupported curved faces enclosed conservatively. Male pins JGE1:2 and JGE1:4 retained. At 6.1 mm, 12 separate native gap/overlap tests against both male pins: minimum gap .17204650534085206 mm, zero positive overlap. Six native regression tests pass. Combined with V28 upper-U continuous fixed-scene certificate, this is a nominal CAD co-motion candidate, not physical force, contact spring, complete release or connected extraction qualification.

## Other tasks

17 completed alternative straight local release trajectories for JX1:7 (2 mm projection along release normal) rejected, mainly wires:6 and wires:37; 388 native comparisons. The 18th trial saved before execution limit, incomplete. JX1:11 not reached. No new JX1:9 shaft, JX1:1 moving reroute, or mechanical common actuator completed in this slice. All calculations stopped. Installed case, PCB, all 12 XIAO paths unchanged.

## Reproducible archive

REMOTE_V29R_jge1_complete_motion_checkpoint.zip: 1187 members, 28836518 bytes, SHA256 6e246b2aeae46e39856a575988f5ac800202401f7bae45fb82115abe1ea1c4fa. CRC pass, all 1163 original members verified byte-identical, no duplicates. Actual STEP, scripts, diagnostics and reports under verification/v29_tool. Exact tested source Git blob IDs:
- analytic_faces.py: 7b8eb440a787104e6aa7d171b4cf79873e65696f
- jge_complete_motion.py: d6ba1fb572a5afb74ab7b23da6b5162467835fa8
- jge_rigid_release.py: 6f154ac419239b9a87680191271d961192cbaa40
- test_jge_rigid_release.py: ed2518921a7f6ef53d57381ce2e95b4411148129
- jge_final_gap.py: 27e6822f90a5646ca6fe63325197f0a21abd0643
- alternate_translation.py: 0fc413aecf808fa5b229208fa3151a0cb4d79f4b

Run the archived replay instructions with pinned geometry. Direct Git network DNS failed, binary and executable replay archive delivered in chat, report published to main. No full tool or strain-relief qualification, electrical, tolerance, material or fabrication/power release.
