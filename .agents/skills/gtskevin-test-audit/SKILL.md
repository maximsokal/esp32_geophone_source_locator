---
name: gtskevin-test-audit
description: Assess changed behavior, choose relevant tests and map remaining verification gaps using the gtskevin audit. Use when explicitly requested.
---
# gtskevin test audit

Read [the pinned audit guide](references/upstream.md) and use its evidence and review criteria. Resolve its relative links from that file.
For this project, default to audit only. Preserve tests, snapshots, thresholds, dependencies, skills, production files and Git history. Report recommended changes separately. Apply edits only on explicit request within the authorized scope.
For TypeScript workflows, use the complete route and mutation checks from `typescript-test-audit` even when the recent diff is empty.

[Source](https://github.com/gtskevin/test-audit-skill/blob/80c259325e13110331f57cdf1e86987b8fbca68e/skill.md) ? [MIT license](LICENSE.md)
