---
name: firmware-c-audit
description: Audit and regression-test geophone firmware across nRF54L15, ESP32 and PocketBeagle2. Use for embedded C/C++ races, stale callbacks, queue loss, BLE retries, scan revisions, STOP recovery, USB archives and result integrity.
---

# Firmware route audit

Work as one agent. Start from the operator's failing action and trace the entire route in the current checkout, including unchanged code. Follow AGENTS.md and docs/ast-grep.md. Inspect manifests to identify which board compiles each source. Preserve local edits. Keep audit-only work read-only outside test output. Apply fixes only when requested.

1. Record SHA, dirty paths, tooling, build flags, fixtures and the expected observable outcome. Map each boundary from caller through queue, state, transport, acknowledgement, storage and consumer. Record production and test file lines, doubles and the first real dependency omitted.
2. For each callback, track object lifetime, owner, cycle/window, role, peer and generation. Check ISR versus worker ownership, lock order, timer cancellation, queue capacity, DMA buffers, short reads, integer bounds and cleanup after partial failures.
3. Exercise one valid control per fault. Generate bounded permutations of duplicate, late, dropped and reordered events around deadlines. Record failing seeds or minimal event sequences. Assert progress, identity and exactly-once effects using an independent observable. Check that generated inputs actually reach the intended branch.
4. Check nRF disconnect after window advance, full event queue and advertising after failed restart plus recycled connection. On ESP32 check partial BLE retry rejection with unchanged and changed placement, stale scan revision, lost STOP reply and repeated STOP. On PB2 cut USB during read, truncate samples, corrupt geometry and verify attempt, rate, coordinates and method after ESP32 import. Test both rate boundaries. Do not change confidence or geometry thresholds.
5. For each critical green test, introduce one plausible defect in an isolated source copy, link it instead of the original and run the same oracle. Require the intended assertion failure and rerun the original. Record surviving, uncovered, equivalent, timeout and compile failures separately. Never count a crash or a build failure as a detection. Prefer existing mutation harnesses.
6. For confirmed defects capture RED, make the smallest contract-preserving fix, then GREEN and independent mutation verification. Run affected integrations, AST and diff gates. Keep method labels, persistence and displayed coordinates separate checks.
7. Report severity, path and line, consequence, evidence, missing case, exact command and exit code. Separate host, simulated transport, target build and physical boards. Never infer hardware success from fixtures or flash hardware without authorization.

## Entry points

- Inspect tests/host/manifest.d/coverage-nrf.json and coverage-wf1.json before selecting python tools/run_host_tests.py --manifest. Run tests/python/test_nrf_cs_production_handlers.py for extracted Zephyr callbacks and its mutants.
- Inspect PocketBeagle2/src/archive/archive.cmake and PocketBeagle2/scripts/pb2.ps1 for host build selection. Use pb2_archive_tests and pb2_usb_storage_e2e_tests. Verify CTest actually selects the binaries.
- Use typescript-test-audit for browser boundaries. Treat text searches and mocked status as limited evidence.

Adapted review criteria from [embedded-review](https://github.com/ylongw/embedded-review), [test-audit](https://github.com/gtskevin/test-audit-skill) and [property-based-testing](https://github.com/trailofbits/skills/tree/main/plugins/property-based-testing/skills/property-based-testing).
