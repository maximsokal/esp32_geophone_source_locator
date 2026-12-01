# REMOTE Stage 5.5.17.4.2 — compact socket and terminal retention candidate

Baseline `9f841f19e6b3ce05b856be794d848bd11d5f7f31`. Geometry-only candidate. No electrical PCB or existing spatial preview changes. Local origin is the root of the exposed male pin; its nominal projection is 6 mm. The previous isolated sleeve generator remains unchanged.

The candidate housing has 2.54 mm pitch, 1.24 mm square lower cavities, 0.92 mm square lower and upper stop apertures, a removable upper cap and 1.65 mm square crimp chambers. Total housing height is 7.6 mm; the chamber starts at Z=6.2 mm and is only 1.4 mm deep. The lower and upper shoulders prevent axial terminal travel beyond the nominal 0.1 mm gaps. Two transverse 0.24 mm diameter dielectric pin envelopes in 0.28 mm bores block cap lift; the pins themselves have no qualified retention feature and tool access, insertion sequence, strength and physical availability are unverified. The cap is not yet a production latch. A connection between the spring contact and the future crimp is not modeled here.

Two opposing leaf geometries are fused to the sleeve at the upper anchors; the lower ends remain free. Free gap 0.58 mm; prescribed mated gap 0.64 mm; nominal deflection 0.03 mm per leaf. The unloaded state intentionally interferes with the nominal male pin; the prescribed mated state has zero positive common volume and surface contact. This is not a mechanical spring solver or proof of contact pressure, plating, resistance, wear or elastic recovery. The first leaf geometry failed the free-end regression because it fused to the sleeve near the tip; the corrected geometry passed.

Nominal internal lower/upper partition widths are 1.30/0.89 mm. 512 arithmetic corners over nine assumed acceptance bands yield minimum total cavity fit 0.10 mm, internal partition 0.86 mm, pin-tip axial clearance to chamber 0.08 mm, terminal stop overlap 0.08 mm and per-leaf geometric travel 0.02 mm. The 1.24–1.26 mm cavity range is deliberately one-sided; actual supplier/manufacturing tolerances are not established. This is not a combined mechanical tolerance analysis; radial/rotational misalignment, lock pin fit and edge-wall strength are outstanding.

For six connector envelopes, 25 obstacle models each (18 reinforced support envelopes reconstructed from source prisms, seven module/board/component envelopes) were checked with CadQuery/OpenCascade. The support reconstruction conservatively fills pockets and omits the rear-left relief. No positive overlap at height 7.6 mm; minimum 0.20 mm to indicator rear supports at JX1/JG1. A deliberately rejected 8.8 mm alternative has four envelope intersections, including XIAO lower seats and both rear indicator supports. This is a source-code-derived conservative screen, not an import of the complete original assembly or a populated assembly motion check. Source: `remote_stage_5_5_16_report.json` sockets, `generate_service_mounts.py` MOUNTS/ENV, `generate_insulated_service_mounts.py` mounts, `generate_reinforced_service_mounts.py` bracket_parts. The local fixture values must be rechecked if these sources change.

18/18 tests passed (10 new + 8 previous) in 3.482 s with CadQuery 2.8.0 in an isolated container; the previous two Python files match Git blob hashes 655a641ccd461cbdce2051ee70845898c4993adb and e195accd3b75ec816fc4d8313ac903add5521361. All four housing patterns (2x6, 1x6, 1x2, 5x1) generated in the tests; five reference STEP solids (1x2 base, cap, left lock pin, free and mated terminal) were exported and re-imported; 2x6 roundtrip also tested. Full checkout/DRC/ERC unavailable; no production qualification. Harwin M20-1180042 is a dimensional orientation only, not the modeled part: https://www.harwin.com/products/M20-1180042. CAD API: https://cadquery.readthedocs.io/en/latest/classreference.html.

Run from project directory:

```sh
python -m unittest -v test_remote_socket_housing.py test_remote_terminal_sleeve.py
python generate_remote_socket_housing.py --out /tmp/remote-socket-housing
```

Next slice 5.5.17.4.3: model the separate conductor and insulation crimps, check the 1.4 mm chamber limitation and consider side-exit/short-pin or modified support geometry if it cannot accommodate a real termination. Do not fabricate or energize.
