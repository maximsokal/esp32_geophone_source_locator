# Stage 5.5.17.4.5.7 — V27R JGE1 flex and external drive pose checkpoint

Source exact REMOTE_V26R_dogleg_tool_motion_checkpoint.zip SHA256 9ebdda32e19720af6c91a2d66326cc575247a8d3e690742d84532e31eb2c6177, 1122 entries, CRC pass. Actual archive/source inspected, CadQuery 2.8.0. Native grill-with-docs unavailable; manual review. Isolated VM, no user PC or CI.

## JGE1 flexible geometry

Exact pinned contacts_fixture.json blob ab89a790af75fee9a4081bcecc6b25803dc6fb24. Both U-shaped nominal centerlines: lift start +Z by h, shorten first straight by h/2, retain both R3 bends and fixed terminal. Seven native geometry samples at 0,1,2,3,4,5,6.1 mm, all material bodies valid, lengths 55.553247870415696 and 43.01541001027217 mm retained within floating point precision. Minimum sampled mutual material distance 1.84 mm. Max-lift STEP 4/4 roundtrip, blob 0352ca55c5ba35b4f6111f1470ec993914ccd4c0. Horizontal projections remain fixed; projected segment distance minus 0.70 mm envelope gives continuous mutual gap lower bound .6949118321185259 mm in idealized model. Five projection regression tests pass. Independent reimport case-only screen at 6.1 mm complete, 4/4 checks, zero violations. Remaining-wire screen incomplete: last saved 36 broad-phase comparisons, two near checks, zero recorded hits, complete=false. Full scene attempt timed out during import. No connected release or assembly acceptance.

## External drive

Computed 101 external shaft pose samples for each of five existing complete static pairs from actual archived socket origins/axes and exact ring contract. Maximum top-end travel mm: JX1:1 2.81504, 3 1.47021, 5 .67005, 7 .84346, 11 .80756. JX1:3 top endpoint separation decreases 3.397038 to 2.981168 mm, other pairs increase. Thus common identical parallel spreading of upper ends is incompatible with these nominal trajectories. Existing JX1:1 still rejected for opening. Pose data not a built actuator. No new accepted shafts for 1/9. Alternate removal for 7/11 not completed. Reruns of 3/5 continuous translation stopped during scene load before certificate; no new certified intervals. Existing V26R case and PCB unchanged.

## Artifact

REMOTE_V27R_jge1_flex_and_drive_pose_checkpoint.zip, 1147 members, 28661587 bytes, SHA256 bb41b4333506e9b893dfbae36ce53833b2a9378621d20f71249351a03ecb2514. CRC pass, no duplicate members, original 1122 members byte-identical. New STEP, pose data, scripts, tests and partial logs under verification/v27_tool. All processes stopped. Full archive supplied in chat, analytical projection code and tests committed. No physical retention, actuator, full tool removal, electrical, tolerance or fabrication/power qualification.
