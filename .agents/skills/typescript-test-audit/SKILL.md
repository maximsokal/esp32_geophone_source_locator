---
name: typescript-test-audit
description: Use when auditing TypeScript or TSX for missing branches, weak assertions, misleading mocks, or broken UI-to-API workflows.
---
# TypeScript test audit

1. Inventory the entire requested workflow before testing, not just the latest diff. For every user action, list: UI entry point ? handler ? state transition ? HTTP request ? backend response ? visible result. Link production files and tests. Mark missing links and untested modules.
2. Record the baseline SHA, commands, exit codes, tests run and skips. Run the repo's existing typechecks for app, tests and E2E, then the relevant Vitest suites. Measure branch coverage with an explicit source include for the whole audited area, including files no test imports. Record exclusions; don't optimize for the percentage.
3. Read the production behavior and assertions side by side. Flag tests that only assert mounting, a mock call, or a snapshot; expected values derived from the code under test; fake timers hiding races; and mocked responses that bypass the failing boundary. Use the actual API contract or captured responses as independent expected evidence.
4. Run targeted StrykerJS mutations on high-risk modules only. Also make temporary behavioral mutations it won't generate: ignore a stale response, disable retry, accept an incomplete scan, or allow a duplicate command. Check whether an existing test fails for the intended reason. Report surviving, uncovered, equivalent and inconclusive mutations separately. Never count a compile error as a behavioral catch.
5. Verify at least one route in Chromium against the real backend or device, without intercepting the boundary being claimed. Label mock, simulator, real backend and hardware evidence separately. If hardware is unavailable, report BLOCKED for that layer, not PASS.
6. Report confirmed product bugs, weak tests and missing cases separately. For each: severity, file:line, user-visible consequence, evidence, and the smallest useful regression. Prefer a regression that fails before the fix and passes after. Do not delete tests, update snapshots to green, loosen assertions or thresholds, install dependencies, or change production code during an audit-only pass.
