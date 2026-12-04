# Stage 5.5.17.4.5.7 — V26R dogleg tool motion and connector checkpoint

Source exact REMOTE_V25R_local_tool_and_extraction_checkpoint.zip SHA256 64aa97492a3fa8ffd35aee33f02b6c34c3ce953268e677b0515204c339e03fb7, 1077 entries, CRC pass. CadQuery 2.8.0. Actual archived STEP, source, tests and official CadQuery class reference reviewed manually; native grill-with-docs unavailable. Isolated VM only; no user PC or CI.

## Dogleg shafts

143 finite static paths, 1471 near native comparisons in individual shaft construction, 11/12 single-solid STEP matches and five pair compound STEP 2/2 plus independent static screens. Tool nominal foreign distance gate .005 mm. All connected components and wires retained, only lid and its screws omitted; JX1:11 asymmetric V25R grip retained. Two or three rods with explicit full-sphere elbow nodes fused to hollow jaw, closing rear only. Endpoint z=46 mm. Exact radius, centerline and individual STEP blob in remote_xiao_v26r_dogleg_fixture.json (51ac171). Pin 9 first jaw missing. Expanded lazy native search interrupted at last saved 50 nodes, 596 edges, 4336 near comparisons, .75 mm grid, no path accepted. Not an impossibility proof.

## Kinematics and motion

Constant neutral-axis arc-length model: actual 200/220 deg rings require grip rotations 2.5721232692 / 5.2831494347 deg, tip travel .04739-.10349 mm, ideal nominal bending strain .00189358768 / .00353585015. No material/load claim. Four tests passed on original and repository-renamed modules. Published source blob 783cddb8ec4197d27e8ff0363477086e6befaac0 and test blob 5200130d2a25b6127e9846b68fa2b972be437650 match tested files. Parallel translation alone is insufficient; common actuator not constructed.

Five sampled opening fractions on five static shaft pairs: pin 1 collision with U301 at .25 and case at .5; others clear against retained foreign bodies. Adaptive continuous rigid-shaft opening screen uses exact native midpoint distances, bbox-corner pivot radius and conservative angular/radial displacement bounds, with sum of bounds for pair distance, 1e-6 mm arithmetic allowance. Fixed scene except selected moving ring. Four accepted pairs: pin 3 16 intervals/1892 checks, 5 8/431, 7 7/195, 11 8/293; total 39/2811. Pin 1 rejected at .5 (22 checks). Conditional numerical certificate, not formal CAD-kernel accuracy, ring deformation or complete assembly proof.

Sampled co-motion with idealized deforming ring and both shafts: 36 states, 33 clear. Pins 3 and 5 all nine states through 2 mm local translation. Pins 7 and 11 seven clear states each through .5 mm translation, rejected at 1 mm (wires:6 / reinforced case). Pin 1 one clear initial state, rejected at .25 opening. Own ring-to-shaft distances explicitly checked at each sampled state; not continuous. Additional continuous opened-group 2-mm translation attempt interrupted before a certificate; preserved incomplete report. No common drive, insertion, force retention or complete ring removal qualified. Tool shaft diameter .17-.26 mm is experimental, no strength/manufacture proof.

## JGE1 release necessary screen

Move actual housing sockets:12..15 and contacts hardware:24/25 upward through ten sampled positions 0..6.1 mm. Keep fixed male pins as intended mating interfaces excluded from foreign overlap screen, classify own wires:24/25/55/56 separately, retain all other components except lid/screws. 202 near comparisons, no positive foreign overlap, four own-wire overlaps in each nonzero position when fixed. Both endpoint length bounds at 6.1 mm pass (distance 28.3381/22.7425 mm vs available 55.5532/43.0154 mm). Does not prove flexible wire motion, continuous disengagement, component extraction or actual serviceability. Other internal connectors not qualified.

## Archive

REMOTE_V26R_dogleg_tool_motion_checkpoint.zip: 1122 entries, 28534754 bytes, SHA256 9ebdda32e19720af6c91a2d66326cc575247a8d3e690742d84532e31eb2c6177. CRC pass, no duplicate members, all original 1077 entries independently byte-identical. Actual STEP, reports, logs, scripts and tests under verification/v26_tool. All 12 nominal wire routes retained, original V24R case/PCB unchanged, no probe installed in PCB. Binary archive supplied in chat. No full ring/tool assembly or physical/material/tolerance/electrical qualification, not fabrication or power release. No pending background work.
