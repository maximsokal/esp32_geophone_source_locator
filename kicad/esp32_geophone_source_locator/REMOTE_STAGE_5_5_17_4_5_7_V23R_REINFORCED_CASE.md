# Stage 5.5.17.4.5.7 — V23R reinforced case and spring-ring checkpoint

Source: REMOTE_V22R_six_supports_integrated_case_complete_KiCad.zip, SHA256 b38d22bcd97eead25f306cec2bac7c67163c29d100c04fbac482efea34bbd2fe, 957 members, CRC pass. CadQuery 2.8.0 in isolated VM. Actual archived scene, source code, installed API and official CadQuery class/export documentation reviewed manually; native grill-with-docs unavailable. No user PC or CI.

## Reinforcement

Actual supports JX1:7 and JX1:11 receive three coaxial solid reinforcement sleeves, radius 1 mm instead of 0.6 mm, 0.8 mm trim at each segment end. All three first tested candidates passed native positive-volume static screening, individual STEP 3/3 and reimport scene replay (26 near comparisons per pass).

| Pin / segment | Start mm | End mm | Length mm | STEP blob |
|---|---|---|---:|---|
| 7 / 0 | (-12.839061030894037,18.53366251213906,36.211025353420744) | (-24.355144963675667,18.53366251213906,39.74199753586915) | 12.045246103757934 | fed13191b1253136e0ef9b0783faa6235362a235 |
| 11 / 1 | (-13.924434340025291,2.7419077722871212,24.82081341935483) | (-14.507593427826242,3.2259644562307055,26.186948878416594) | 1.5622776601683803 | 023ac4672b3777b3d69e70b54278cd95c2afbf1f |
| 11 / 2 | (-15.606213373649753,3.4738367500156215,26.886509779218066) | (-24.32,3.4738367500156215,26.886509779218066) | 8.713786626350247 | 40875aa43a5a7cb9dde89036bc7d03dac4b62750 |

All six existing 2-mm local cap release envelopes screened against new sleeves (36 comparisons, zero hits); all three sleeve pairs screened. Case fused sequentially; unchanged 1e-5 mm3 adaptive volume-balance gate, maximum error 5.27e-9 mm3. Added volume 44.879657444708 mm3. Exterior bounds unchanged, final solid and STEP property/boundary gate 1/1. Reinforced case blob 2667d10d9616bef3c08905af7520f6d6d326d5ac. 18/18 detachable-body overlap screens clear after case import.

Conditional beam-energy calculation (bending, torsion, axial, shear; E=2000 MPa, Poisson=.35, load 1 N at first support point along cap-release direction): JX1:7 compliance .8714388169859282 -> .2402057394162713 mm/N, reduction 72.4357%; JX1:11 2.2785126985319875 -> .6672690716157371 mm/N, reduction 70.7147%. Peak nominal stresses at unchanged narrow ends remain 37.41995054678331 and 56.47449339995696 MPa. Four analytical regression tests passed. Not FEA, no confirmed material, loads, junction stress, print anisotropy or strength qualification.

## Six spring-ring probes (not installed)

Annular sector swept along actual straight/circular guide centerline, thickness .12 mm, axial width .4 mm, inner radius .755 mm, outer .875 mm. Seventeen static candidates tested, six accepted individually. Positive-volume screen of cap translated outward .1 mm indicates geometric obstruction only, not holding force or self-retention. Axial capture, spring material/opening, engagement features and retention load not qualified.

| Pin | Center along 2-mm channel (mm) | Coverage (deg) | Individual STEP blob |
|---|---:|---:|---|
| 1 | 1.0 | 220 | 48bf4215450c2454e373ee26ab900be1353734c2 |
| 3 | 1.0 | 200 | 4b92469089ee3a29a6fe55c9c6cbed8d23421e27 |
| 5 | .4 | 200 | e4e67c45a752f25050ef3f553362879a3f274be6 |
| 7 | 1.0 | 220 | 486005f60e23d6b8c12f109674e9a528a1ff1494 |
| 9 | 1.0 | 200 | cab2a609419c313086b86a44d1a476958a5f8b43 |
| 11 | 1.0 | 200 | 8ad4ee2173a3fcd0ff2cbfb577e754fc0e6fb18d |

Joint compound STEP 6/6, blob 8a9cf5d2b42b06c1a498e74890362512f1b20add; 15/15 pair screens and 94 near scene screens of the individually imported rings against reinforced case and retained scene clear. No positive-volume overlap claim beyond the screens; no manufacturing clearance qualification. Generic straight tool cylinder diameter 1 mm, reach 160 mm, along cap-release direction: all six blocked. Additional diameter .5 mm, length 160 mm, radial azimuths 0,+45,-45,+85,-85 relative to cap outward normal: 30/30 blocked, 1407 near native comparisons. Scene includes lid, so these are installed/closed-scene probes, not a complete staged lid-off assembly search. Exact first-hit names and volumes preserved; examples U301, GEO1, J6, substrate, antenna, screw stops, reinforced case. No conclusion of impossibility; next work must explicitly define lid removal and assembly order, clip engagement and axial retention, then search staged external access and qualify loads. Rings are not inserted in PCB preview.

## Artifact

REMOTE_V23R_reinforced_case_and_spring_ring_checkpoint.zip, 989 members, 25933143 bytes, SHA256 3047cd7196c4e543b9fffb8a32002e32c360845a089222da4a6c51379bb5edf3. CRC pass and all 957 source members independently byte-identical. Native geometry, exact candidate coordinates, source scripts, tests and logs in verification/reinforcement. New REMOTE PCB remote_spatial_preview_V23R_reinforced_case_experiment.kicad_pcb (55 model references, 110 UUIDs) and full PCB diploma_spatial_preview_four_remote_V23R_reinforced_case_experiment.kicad_pcb (282 model references, 830 UUIDs), all model paths exist; only case model references replaced, rings kept separate. Archive supplied in chat, not committed binary. All 12 nominal wire routes retained. No full assembly, fastener, physical retention, material, tolerance, electrical or power qualification. Not a fabrication release.
