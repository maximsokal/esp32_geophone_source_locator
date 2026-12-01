# Stage 5.5.17.4.5.4 — integrated sensor wire candidates

Partial design candidate, not full assembly qualification. Baseline dbc140e2367f3568d4ca7f083ce0fcba1723f301. The previous integration attempt failed native common-volume matching of a reimported complex solid. The replacement roundtrip gate matches every solid uniquely by bounding box, volume, surface area and centroid and samples each edge at five normalized parameters against the other body's boundary in both directions. It rejects missing/ambiguous matches. It is a finite geometry screen, not a proof of exact B-rep equivalence.

## Inputs

The committed contacts_fixture.json must retain Git blob ab89a790af75fee9a4081bcecc6b25803dc6fb24. Three exact prior artifacts were obtained from the earlier conversation attachments and natively imported, not reconstructed:

| File | Git blob | Solids |
|---|---|---:|
| REMOTE_sensor_bare_core_contacts_candidate.step | 5df54864198828d5982f34bb9cd6f7064b8b32a3 | 4 |
| REMOTE_BMP280_contact_candidates.step | 92ab47ed290516a9943344f73e52953e861265fb | 12 |
| REMOTE_XIAO_service_revision_candidate.step | af693d8075a3d132eb413e131d9fc978fd4036f3 | 22 |

These exact STEP files and the complete output report are supplied in the conversation verification archive, not embedded in the repository. Regenerating them can change STEP header timestamps and hence their Git hashes. Do not relax the pinned input hash check to accept unverified artifacts. The dedicated artifact-dependent test module is explicitly invoked after extracting the archive, rather than being an unconditional default-discovery test that fails on a checkout without these files.

## Verified result

CadQuery 2.8.0. Ten approach paths reconstructed from the exact published fixture, with 3 mm arc radii and tangent joints. The 10 bare copper extensions were matched against imported bodies and fused into 10 single valid copper solids. Six BMP solder candidates remain separate bodies. 10 insulation solids. Every pair of wire groups screened: 45/45, minimum native gap 0.23197649680721844 mm. 220/220 checks against the exact 22-body XIAO local revision candidate, conservative minimum bounding-box gap 12.583024148828454 mm.

Native CLI STEP roundtrip: 26/26 unique body matches, volume 113.0945523903763 mm3. Output Git blob 15dfb3f14242e3e602c830b11f11c23f85aea1e5. Maximum errors: bounds 1.0000003669574653e-7 mm, volume 5.790035118025116e-12 mm3, area 1.48929757415317e-11 mm2, centroid 6.415632365849181e-12 mm, sampled boundary 9.29486655894756e-12 mm. Threshold 1e-5 for each separately. The shifted-hole regression intentionally preserves volume and bounds; it is rejected by the new gate. Duplicate identity is also rejected.

RED: three missing-API errors in test_roundtrip_geometry. GREEN: 7/7 in 60.625 s, py_compile PASS, fresh separate CLI exit 0. The exact tested blobs are recorded in the commit. No full repository suite, independent review or native grill-with-docs (unavailable). GitHub DNS still failed from the isolated CAD environment; manual source review, no user PC or CI.

## Reproduction

Extract the complete verification archive into an isolated directory (it includes the exact inputs, fixture, scripts, logs and outputs). With CadQuery 2.8.0:

```sh
python -m unittest -v test_roundtrip_geometry verify_remote_integrated_sensor_wires
python generate_remote_integrated_sensor_wires.py --fixture contacts_fixture.json --sensor-step REMOTE_sensor_bare_core_contacts_candidate.step --bmp-step REMOTE_BMP280_contact_candidates.step --xiao-step REMOTE_XIAO_service_revision_candidate.step --out result-new
```

## Remaining blockers

The active PCB/enclosure/assembly is unchanged. No prior terminal copper import, four remaining BMI routes JG1:1,4,5,6, downstream XIAO wires, actual wall-hole relocation, D11/D12 electrical continuity, geophone resistor registration, actual solder joints or full assembly qualification. Ten continuous candidates from the prior approach launch interface to the nominal contacts, not ten fully qualified component wires. Qualified full wires remain 0/26, interboard 5/5, overall stage 3/7 complete. No manufacturing release.
