# Stage 5.5.17.4.5.5 — spatial escape and continuous current-clamp motion

Partial candidate. Exact source V12 full KiCad archive SHA-256 4e1934312e73beaad533d8692ba760e8619c53b9d61eac7b1a0155b1ecc7868c (529 entries, ZIP CRC clean). CAD sources and previous tests reviewed manually; native grill-with-docs is unavailable. CadQuery 2.8.0. No user PC or CI.

## Three-dimensional escape family

Replace the search restriction to one plane by three tangent circular bends with radii 3 mm and independent plane tilt/twist, preserving original crimps, enclosure and other retained bodies. Only the six old outer wire material pairs and six existing clamp bodies are omitted in the experimental alternative scene; they are not removed in the actual V12 preview.

912 parameter combinations: 54 native static passes, all JX1:3. Independently replay the selected JX1:3 route (lead .1 mm, azimuth 180 deg, tilt 60 deg, twist -60 deg, span 0, length 11.322873423572375 mm, end [-21.23567604949415,12.085836543402007,14.291600107906111]). 1226 native static checks, 66 retained wire gap checks; zero hits; lower bound .7083996920938915 mm. Both source material joints fused; 2/2 individual STEP roundtrip checks, exact replay artifact blob b32f837ad5b3e5a0fa7feec40ebfee7848853f66. This is an escape section only, not a complete wire or an installed replacement.

Re-screen the 979 prior planar candidates and 54 new spatial ones against V12. All 1033 pass individual static overlap screens. 425014 conservative sampled centerline compatibility comparisons (subtract combined sample error and jacket radii), 4140 finite selection nodes. Best compatible subset within this family is still three (1,5,11, planar). Native selected pair clearance lower bound .26433986665422304 mm and STEP 6/6 pass; retained wire clearance not qualified for that entire alternative set. Do not install subsets or assert that six paths are geometrically impossible. Repeating the same U-turn families is low-value; next design review should consider changes to source crimp exit orientation or distribution into two distinct corridors before committing a final clamp.

Reverse lattice search for remaining internal wires 6,10,12 with expanded region and 1/.75 mm spacing, V12 retained scene: exhausted 4/6,1/2,1/1 states respectively, zero accepted. This is a finite raster search result, not a geometric impossibility proof. Exploratory alternative terminal-angle probe stopped with no usable results (worker stall). No route count increment.

## Continuous motion of existing V12 clamp

Use exact pinned V12 group geometry and original screw shape matching. For pure translation in +X, sweep the coaxial screw shaft/head analytically over 3.25 mm. For the cover, use initial solid plus all non-tangent boundary-face prisms over 4 mm: plane prisms and validated single-valued half-cylinder/half-torus projections. Tangent planar and axial cylinder faces have zero swept 3D volume. Unsupported curved faces use conservative swept AABBs; any conservative overlap blocks acceptance. An initial conservative-only curved-face diagnostic reported false-positive candidates on the groove wires; the exact analytic surface classification resolves them.

Independent CLI replay with aggregate intersection bound: screws 1231/1231 checks each (8/20 near pairs), cover 18 envelopes and 22122 checks (192 near pairs), total 24584. No exact or conservative hits and maximum aggregate common-volume upper bound 0 mm3 as computed by the native kernel. Acceptance threshold 1e-6 mm3, touching allowed. This qualifies only the stated continuous linear nominal removal/insertion paths with both screws removed before the cover. No proof of screwdriver access, screw rotation/thread engagement, clamp loading/strength, tolerance stack, physical solder, or complete populated assembly motion. Final clamp not redesigned pending six compatible outer routes.

## Reproduction

Apply the four new tested Python files from the repository to the normalized complete V12 archive. Exact diagnostic inputs, logs, STEP candidates and reports supplied in conversation verification ZIP. Exploratory search scripts use /tmp/cadnext and are diagnostic, not standalone portable commands. In the V12 KiCad directory with CadQuery 2.8.0:

```sh
python -m unittest -v test_remote_clamp_continuous_motion test_remote_xiao_spatial_escape_candidate
python verify_remote_clamp_continuous_motion.py --out /tmp/continuous_verified.json
python generate_remote_xiao_spatial_escape_candidate.py --out /tmp/spatial-replay
```

8/8 focused tests and py_compile passed. V12/V11 unchanged; only verified code, summary and documentation published. 3/12 complete nominal XIAO routes; 9 remaining. No full assembly or fabrication release.
