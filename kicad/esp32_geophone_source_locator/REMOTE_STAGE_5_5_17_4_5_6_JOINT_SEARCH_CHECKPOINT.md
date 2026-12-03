# Stage 5.5.17.4.5.6 — joint search checkpoint

Input: user reattached exact V16 archive, SHA256 ca49872bc978b0713ae08d51b1892668470353d37b3fa6c59e0126c6c841a046, 696 entries, CRC pass. CadQuery 2.8.0, native scene 1253 bodies. Source and geometry reviewed manually; grill-with-docs unavailable. Isolated VM; no user PC or CI. No new installed full route.

## Finite searches

- Tangent-preserving axis shifts of the actual recovered paths: JX1:1 55, JX1:3 99, JX1:11 77. Radius 3 mm retained. 17303 sampled pair checks, threshold 0.8 mm centerline distance (not a native acceptance gate): 1/3 zero, 1/11 2940, 3/11 5292. Twenty changed-segment native trials: sixteen rejected, four individually screened (3 dy +/-0.5, 1 dy +0.5, 11 dz +0.5). No coinstallation qualified.
- Direct two-turn tail replanning: 37 analytic candidates. Nine native JX1:11 trials rejected: U301:0 six, target:9:env two, JX1:4 one.
- Local two-arc S-offset JX1:11: 75 candidates. Thirteen completed native trials all rejected due to wires:9 (JX1:10) clearance. Search stopped; not an impossibility proof.
- Arbitrary-angle two-bend JX1:7/9 search: 786384 direction checks, 1042 nonnegative-straight analytical solutions, 260 retained candidates (123/137). Forty-eight native first-hit screens, 24 per pin, all rejected. JX1:7 first hits wires:8 (JX1:9 copper) 21, wires:39 (JX1:9 jacket) two, JX1:0 one. JX1:9 first hits REMOTE_main_screw_stop_tabs_candidate:31 nineteen, :27 one, JX1:0 three, wires:6 one. These are finite sampled search results, not universal routing impossibility.

## Decision and next geometry work

Change the topology of the approach to JX1:1/3 instead of globally shifting both. Re-evaluate the JX1:11 crossing with JX1:10; retain radius and clearance requirements. Jointly redesign JX1:7/9 launch geometry around the identified screw-stop features without weakening the supports or moving the connector. Do not design the final clamp until routes are mutually qualified. Full static, motion, electrical, tolerance, STEP reimport and assembly acceptance remain pending.

## Checkpoint artifact

REMOTE_V16_joint_routing_checkpoint.zip, 18277801 bytes, 718 entries, SHA256 c42fa43ad38589490d9c44adcf1e16618c985978729cbfeed9ea164787c40561. CRC pass, all original 696 members byte-identical. New folder verification/stage17_joint_search contains scripts, reports, actual candidate centerlines, logs and reproduction notes; exploratory scripts use /tmp/v16 and /tmp/v17. Artifact delivered in chat, not stored as a binary in GitHub; direct git network access failed DNS. No dangling model references added. V16 remains 8/12 nominal XIAO routes, no final clamp, not fabrication release.
