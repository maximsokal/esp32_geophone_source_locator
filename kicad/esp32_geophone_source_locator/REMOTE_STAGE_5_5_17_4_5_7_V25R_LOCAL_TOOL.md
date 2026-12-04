# Stage 5.5.17.4.5.7 — V25R local two-socket tool and extraction checkpoint

Source: REMOTE_V24R_root_reinforcement_axial_stop_checkpoint.zip, SHA256 c005cf0e6598b77ef878a05f7b0a50ec1f51823e5f3dc4335f074b37eb3ac11b, 1058 members, CRC pass. Native CadQuery 2.8.0; actual archived scripts, geometry and CadQuery class reference reviewed manually; native grill-with-docs unavailable. Isolated VM, no user PC or GitHub CI.

## Local jaw probes

Construct two coaxial hollow tubes engaging the actual radial ring grip tabs, nominal radial gap .01 mm, min foreign-body distance .005 mm. Initial 12 pair trials, 309 first-pass near distance comparisons. Five pairs pass local static screen and STEP 10/10, then 147 post-import near comparisons. Exact swept volume of a through-bore tube translating along its own axis is a longer tube with identical radii. Use union of each independent jaw's positions and compare both swept envelopes, not just endpoints. 872 near distance comparisons during the initial withdrawal search. All connected components retained, only lid and lid screws omitted. Four native geometry regression tests pass. Published socket_geometry.py and test_socket_geometry.py; repository blob hashes match tested originals a5ce90b255d35b2d5692336397d1770bbd3c577a and 16e431627fd3358699cc3769b53fa498627a0634.

| pin | local pair STEP blob | longest tested clear independent coaxial withdrawal mm | next tested travel blocked mm |
| --- | --- | ---: | ---: |
| 1 | 95248f548164f223b94570cb25e29ca03daa0cdb | 2 | 10 |
| 3 | 6b599ec865589b95ef89eeb29ed5ba5e5b8c0a63 | 1 | 2 |
| 5 | b9fd9b6c52bb49234a2b0788c9392f0bd37cd580 | 1 | 2 |
| 7 | 58b8fbb9580e8db058ac1805d5bebb5b8bcfd9b2 | 10 | 160 |
| 9 | ed3f984451d4c50f0bceae1844a693ccfc6e9a36 | 1 | 2 |

JX1:11 original grip geometry rejects all four tested socket variants on one side against case. Asymmetric positive grip angular inset 16 deg rather than 8 deg, radius .06 mm, length .16 mm, negative grip unchanged. First revised trial passed local pre-export jaw distance and continuous coaxial withdrawal 1 mm; 2 mm blocked by wires:3. Compound of modified ring and two jaws STEP 3/3, blob 526ccd5895036648e2fa0a988a40d9d4d1a3a954. No full post-import scene replay or repeat ring-opening/axial-retention screen for this modified ring; do not install it as accepted hardware. Thin socket walls (.025-.04 mm on selected jaws) and extremely small clearances are geometry experiments, not manufacturing specifications. No linkage, shafts, actuator, tool force transmission, actual continuous deformation of rings or complete insertion/extraction outside case qualified. Independent coaxial socket withdrawal does not imply simultaneous ring opening or removal.

## Connected geophone extraction necessary condition

Actual source contacts_fixture.json blob ab89a790af75fee9a4081bcecc6b25803dc6fb24, analytical path_edges, archived scene inventory. Geophone lower extent z=2 mm, case upper extent z=44 mm: pure +Z extraction needs at least 42 mm travel. Fixed launch interfaces and inextensible nominal extension assumed. JGE1:1 length 55.5532478704 mm, required straight endpoint separation 66.1579927144 mm, deficit 10.6047448440 mm; JGE1:2 length 43.0154100103 mm, separation 63.9613289418 mm, deficit 20.9459189315 mm. Maximum +Z travel under these conditions 30.3451647384 and 19.5906418915 mm. Thus counterfactual omission of GEO1 cannot be substituted for a qualified connected extraction operation. Not proof against arbitrary flexible harness movement or rotation. Other internal components' extraction unqualified.

## Preserved artifact

REMOTE_V25R_local_tool_and_extraction_checkpoint.zip, 1077 entries, 28327423 bytes, SHA256 64aa97492a3fa8ffd35aee33f02b6c34c3ce953268e677b0515204c339e03fb7. CRC pass, all 1058 original members byte-identical, no duplicate members. New scripts, native STEP probes, reports and logs under verification/v25_tool. All V24R case, PCB and wire models unchanged. Source artifact delivered in chat because direct git network DNS failed. Existing V24R remains authoritative for actual installed nominal geometry, no new PCB integration. 0/6 fully qualified ring mount/removal operations; no full harness assembly, physical retention, material, tool manufacture, tolerance, electrical, or fabrication/power release.
