# Phone Lab Structural Guide A/B

Start one Phone Lab server with `npm.cmd --prefix webui run phone-lab` from the repository root. Keep the same source and server for all arms. Use the printed phone URL with `?structuralGuide=on` for ON and `?structuralGuide=off` for OFF. Open the full URL before entering XR. The URL parameter is recognized only on pages served by Phone Lab. Leave the technical panel closed and make no manual marks during the timed passes.

## Restore the same input for each Continue

Use the Phone Lab fake device. Keep immutable copies of the input scan and its tags sidecar. The successful Fresh from `2026-11-30_145149` provides a known input pair. Restore and read back both files before each arm while the device is idle, then reload the phone page. The commands below target the default **local Phone Lab** port and overwrite its staging files.

```powershell
$seed = 'logs/phone-lab/2026-11-30_145149/saves'
$source = @{
  scan = Join-Path $seed '2026-11-30T12-54-51-579Z_scan_151688.bin'
  tags = Join-Path $seed '2026-11-30T12-54-52-342Z_tags_869.bin'
}
$api = 'https://127.0.0.1:5443/api/control?object_id=OBJ_0001&session_id=staging'
$copyDir = '.test-build/issue45-guide-ab/seed-readback'
New-Item -ItemType Directory -Force $copyDir | Out-Null
foreach ($kind in 'scan', 'tags') {
  $file = $source[$kind]
  $readback = Join-Path $copyDir "$kind.bin"
  curl.exe -kfsS -X POST --data-binary "@$file" "$api&scan=save&kind=$kind"
  if ($LASTEXITCODE -ne 0) { throw "Phone Lab save failed for $kind" }
  curl.exe -kfsS -X POST -o $readback "$api&scan=load&kind=$kind"
  if ($LASTEXITCODE -ne 0 -or (Get-FileHash $file).Hash -ne (Get-FileHash $readback).Hash) {
    throw "Phone Lab input mismatch for $kind"
  }
  Get-FileHash $readback
}
curl.exe -kfsS -X POST "$api&scan=info"
```

Compare the logged `XR_RELOCK_START.baseScanFrameId` across arms. For this pair it is `scan-crc32:9310d927`. Archive each arm's output before restoring the seed again. Use one ON/OFF pair and a second pair in the reverse order. Keep the phone, scene, scan route, lighting, capture settings and duration the same. Run the same sequence for Fresh with an empty starting scan.

## Compare

- Record the Phone Lab build ID and `XR_STRUCTURAL_GUIDE_MODE` for each pass. Check `SCAN_WORKER_LIFECYCLE` and the Guide analysis events for a positive ON control and zero Guide jobs in OFF. OFF also skips the RGB line-evidence jobs that feed Guide certification. Matched RGB still feeds depth fusion.
- Compare Frame P50/P95, FrameWork P95, AprilTag Capture and Decode, retained poses per tag and busy drops. Use `XR_FUSION_STATS` for actual fusion-worker timings and accepted, dropped and lost frames. Compare window percentiles and frame counts together. Use `XR_LIVE_MESH_BUILD_STATS` and `XR_LIVE_MESH_RENDER_STATS` for build and upload rates per reported interval.
- Compare saved sensor coordinates and pairwise distances, distinguishing inherited coordinates from fresh estimates. Check relock, overlap, RMS, stable point gain and successful reload. Evaluate repeatability and registration stability until an independent physical reference is available.

For a separate AprilTag capture profile, append `tagCaptureProfile=on` to both Phone Lab URLs. Keep that setting identical in both arms. `XR_TAG_CAPTURE_PROFILE` reports counts and p50/p95 in milliseconds per window. Compare camera setup, blit, GPU submission, fence polling, buffer allocation, pixel copy and listener handoff. Fence age includes the time until the next poll. Handoff measures synchronous dispatch. Decode remains in `XR_TAG_STATS`. Profiling leaves capture resolution and cadence unchanged.

## Manual placement scope

- The certified-edge path in `manualPlacementPreview.ts` uses `getLatestProjectRay`. That ray can use a newer view than the captured projection used by a pending manual action.
- A pending manual placement has no separate cancel action. Finish and XR lifecycle guards still prevent a late commit.
- The live UI had no manual-mode entry in `d223c441`. The runtime path remains separate from the ordinary scan.
- The current test round-trips an artifact and checks restored viewport inputs. Operator Save/Reload through the device API remains unverified.

These limitations are outside the ordinary-scan A/B, which runs without manual placement.
