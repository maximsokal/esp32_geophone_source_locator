# Stage 5.5.17.4.5.6 — V21R restored twelve nominal routes

This is a reproducible replacement for the previously unsaved V19/V20 geometry, not a claim that the old unsaved geometry was recovered. Source exact V18 archive SHA256 927167459bcd7bd026a738049be981dbaad16cbbae3b67cd49326caca71f55cc. CadQuery 2.8.0, native scene 1243 bodies. Manual source/geometry review; native grill-with-docs unavailable. Isolated VM only, no user PC or GitHub CI.

## Search and acceptance

Bidirectional spatial search using R3 tangent arcs and exact two-bend joins; approximate raster only for candidate generation. Initial pools 12 each for 1/7/11. Seed 93801: 11791/11986/17902 iterations, 9806/3275/1247 bridge attempts. Initial sampled centerline combinations: 78 compatible 1/11 pairs, no compatible triples at .85 mm threshold. Individually checked initial JX1:11 alternative 77.345419 mm conflicts with chosen JX1:1 and is not installed. Reserved JX1:1 search for 11, seed 193801, 10630 iterations and 3957 bridge attempts, 12 candidates. Reserved 1/11 search for 7, seed 193807, 22804 iterations and 3514 bridge attempts, 12 candidates.

Native face-distance/positive-volume overlap and containment screening, source/terminal tangency, exact R3, continuous swept volume, conductor/insulation partition, pad contact and STEP roundtrip. All new routes screened sequentially against retained actual geometry and earlier accepted material bodies. For 1/11/7 respectively: 45/45/65 segments, 59664/59664/84524 broad-phase and native-screen comparisons, 132 whole foreign-wire material comparisons per route. These counts include bounding-box rejections and are not counts of expensive Boolean intersections. Conservative gap lower bound .1 mm, no claim of exact minimum. Nominal contact area .160849543864 mm2 each. Independent JX1:1 builder replay 2/2. Three precise compressed centerline fixtures published separately and Git blob hashes verified.

| pin | extension length including bare tip mm | STEP blob |
| --- | ---: | --- |
| 1 | 94.01019100683047 | 9440d8920aa3714e6e296bb8ebd4739ec0beac5d |
| 11 | 85.75667608269836 | ff68af584b39cdd1a3c1c64ff62d9bd5babe09c9 |
| 7 | 134.90024387684235 | 37514ad187b367bf840bf1299235a386c4c5a8ce |

Independent final four-material pair clearance lower bounds: 1/7 .14976875885609633 mm; 1/11 .15368178959065082 mm; 7/11 1.2315721570409934 mm. 68/68 wire group STEP matches, six changed boundary matches, 62 retained bodies, hardware unchanged. Wire group blob 134002d2fc11e28b8c8c9fbc6f7548de02c49742. REMOTE preview 54 refs / 110 UUIDs, full preview 278 refs / 830 UUIDs. Original 791 archive members independently verified byte-identical in new archive. All twelve nominal routes installed in experimental V21R. New paths are relatively long; no minimum-length optimality or physical wire assembly/pullout claim.

## Archives

V19R one new route: 820 entries, 22975438 bytes, SHA256 d39c780e56d897e3c588fed6e8cc18b85380bfdcdf7e5203299d04cabe882756.
V20R two new routes: 834 entries, 23217611 bytes, SHA256 bda2dc5b852aa2b0e5e4514bdf73dc0f74b5c513ae8d08f7fadcebcbfa4bdf01.
V21R all twelve: REMOTE_V21R_restored_routes_complete_KiCad.zip, 842 entries, 23480115 bytes, SHA256 868d5f89b5a3181265f44c22d9a463f7168ea2e6962f6eb59e6627de3af7a8ca, CRC pass. Actual STEP, PCB, centerlines, scripts, logs, source V18 contents and reports in archive. Open remote_spatial_preview_V21R_restored_routes_experiment.kicad_pcb. Archived exploratory scripts are not production-grade or qualified general-purpose geometry validators. Direct git network DNS failed; binary archive delivered in chat, exact new route fixtures and one independent builder committed to main.

## Limits

No final clamp, motion/assembly verification, native KiCad DRC, solder/electrical continuity, fatigue, tolerance or material strength qualification. TP14:1 electrical link remains blocked by the previous contract. Not manufacturing/power release. Do not confuse nominal route count with physical harness qualification. Next: final anchored removable clamp and qualification. Keep exact V21R archive available before continuing.
