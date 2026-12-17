# nRF BLE Channel Sounding replay, 2026-12-17

Base f89006327a5a902344ef40c149326bb3bde1a234 plus the shared estimator. The comparison is between the historical dataset replay and the firmware policy in that commit. It does not measure an improvement in deployed firmware.

## Reproduction

Use NCS 3.4.0, Python with pyarrow, the local BLE datasets and the repository host compiler. From the root run

    python -m pytest -q tests/python/test_ble6_replay_firmware_policy.py
    python tools/ble6_compare_range_policy.py

Reports and batch input hashes are in .test-build/ble6-policy-comparison. Each batch produces legacy.bin and firmware.bin from identical inputs. All 75 channels are assumed planned. The host FFT is a shim. OWL indoor and outdoor use stride 1, excluding other technologies and avoiding the duplicate combined file. Wieme has no RTT. Its raw tone pairs go through the production collector. Waves has no ground truth and is excluded from accuracy metrics.

## Parity

A separate host check extracted the estimator body starting at cs_de_calc from the base commit. It passed the same four synthetic IQ and tone masks through the installed NCS code and compared with the current binary sidecar. Values below are calibrated mm.

| Case | Method | mm | Confidence | Reason |
|---|---|---:|---:|---|
| Clean bin 12 | IFFT | 1713 | 1000 | ok |
| Early peak and stronger reflection | IFFT | 1481 | 400 | rtt_missing |
| 3.3 m source with 30 missing tones | Phase | 1500 | 400 | phase_fallback |
| 14 m source with 30 missing tones | IFFT | 9529 | 400 | wide_gap |

The separate post-SDK fixture of 1799 mm IFFT and 2190 mm phase gives 390 mm and 400 at full coverage. The 500 gate excludes it.

## Results

Acceptance requires a valid candidate and confidence >= 500. Denominators are replayable procedures. P95 is the linearly interpolated 95th percentile of absolute error in metres among accepted attempts. The final two columns compare the intersection accepted by both policies.

| Source | Replayed | Failed source rows | Old accepted | Current accepted | Old P95 | Current P95 | Common old P95 | Common current P95 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Wieme | 21375 | 0 | 1979 | 2099 | 1.260 | 1.259 | 1.260 | 1.260 |
| OWL indoor | 64780 | 20 | 305 | 324 | 6.974 | 6.966 | 6.974 | 6.974 |
| OWL outdoor | 188677 | 5723 | 5203 | 5455 | 1.188 | 1.182 | 1.188 | 1.182 |

All 391 additional acceptances were within 2 m. No prior acceptances were lost. No phase_fallback cleared 500. For OWL, join successful BLE-CS rows in original file order to firmware.bin, verify exact counts and group by field 4 (method). Both policies accepted 191 indoor and 2 outdoor primary phase results. All 193 exceeded 2 m absolute error. Current IFFT exceeded 2 m on 1/133 indoor and 0/5453 outdoor attempts. Phase and RTT require independent calibration and held-out validation before changing their scoring. These are per-attempt observations on other equipment. They do not establish five-node geometry accuracy, RF stability, or G4 timeout causes.
