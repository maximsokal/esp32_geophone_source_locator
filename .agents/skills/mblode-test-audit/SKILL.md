---
name: mblode-test-audit
description: Identify weak assertions and misleading mocks using the mblode retention criteria. Use when explicitly requested.
---
# mblode test audit

Read [the pinned audit guide](references/upstream.md) and use its evidence and review criteria. Resolve its relative links from that file.
For this project, default to audit only. Preserve tests, snapshots, thresholds, dependencies, skills, production files and Git history. Report recommended changes separately. Apply edits only on explicit request within the authorized scope.
For TypeScript workflows, use the complete route and mutation checks from `typescript-test-audit` even when the recent diff is empty.

[Source](https://github.com/mblode/agent-skills/blob/63e973e12d9bac2f69f10a7cda2bec2fbd399c5a/skills/test-audit/SKILL.md) ? [MIT license](LICENSE.md)
