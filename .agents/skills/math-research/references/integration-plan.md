# OpenAI Math integration plan

Reviewed 2026-12-02 against the repository at e9f5c24c127f55f9aa367584cad805b7c56c6097 and OpenAI Math at 3344da59991ed94f9ba711217b29c1d760badfa6.

## Goal and limits

Give AI developers a small, on-demand path to mathematical research for this project. Keep it outside the application, firmware, production dependencies, build requirements, and release artifacts.

## Repository review

- The tracked skill convention is .agents/skills/<name>/SKILL.md with optional references. There is one UI-specific skill and no math skill.
- AGENTS.md is the primary local agent contract. CLAUDE.md delegates discovery and execution through .claude/agents/codex-worker.md and may use .claude/agents/gemini-cli-reviewer.md. No GEMINI.md exists. These instruction files are ignored by the current repository, so local routing edits will not appear in Git status.
- ARCHITECTURE.md documents TDOA, robust and velocity-free localization, voxel paths, eikonal travel times, and WebUI geometry. It says FIR/IIR, band-pass, notch, FFT, and cross-correlation remain placeholders.
- Open issue #62 already owns proof applicability and numerical counterexamples. It names downstream owners for BLE geometry, localization, spatial work, DSP, and independent truth. Updating #62 avoids a duplicate issue.
- .test-build/ is ignored. It can hold only the pinned catalog and selected source files; the full corpus is not needed.
- The pinned upstream README describes 730 manuscripts in 375 families, calls the collection raw research data, warns that some results are unformalized and may have issues, and reports about 42% of top-line results formalized. Its reasoning traces are abridged summaries.
- OpenAI Math's Lean toolchain is 4.34.1. Its Lake manifest pins Mathlib 4 at d13f23b723b8a846827a245b89c10fc7d3f11612. The Lean README recommends building small portions. The Comparator README requires separate tools and does not claim a result was built.
- The required grill-me and grill-with-docs commands are not installed. Equivalent review used the current source, tests, architecture, issue records, and pinned upstream documentation. The supplied task already resolves the integration scope, so no grill-me question remains.

## Approach

Add one focused skill in the existing .agents/skills location. Use rg over the pinned CONTENTS.md and formalization.yaml instead of adding a search program. Keep the source cache under the already ignored .test-build/ path. Add a project map that records current algorithms and rejects nearby but inapplicable results. Add short routing notes to existing local agent instructions. Add findings to issue #62. Do not create another issue or change production code.

This uses the current repository conventions, keeps the catalog out of model context until a math task needs it, and avoids new development or production dependencies.

## Work plan

1. Create the math-research skill with a discriminating description, pinned revision, cache boundary, deterministic search instructions, and separate formal and engineering status.
2. Add a project map for geometry, TDOA, DSP, graph and voxel algorithms, statistical estimation, and machine learning research. Record matched OpenAI Math families with exact theorem scope, Lean status, project files, issues, risks, tests, and explicit applicability decisions.
3. Add brief routing pointers to AGENTS.md, CLAUDE.md, and the existing Claude worker/reviewer instructions. Do not create GEMINI.md.
4. Add a concise, additive comment to existing issue #62. Do not create or close issues.
5. Verify the skill structure, source retrieval, upstream links and pinned revision, ignored cache, instruction routing, and diff whitespace. Do not run production builds: no source, build, or dependency files are in scope.

## Acceptance evidence

- A repository-local skill is discoverable from the existing .agents/skills path.
- A deterministic query against the pinned catalog returns candidate results and the map explains why they do or do not apply.
- Each screened result records a pinned URL, family, theorem and assumptions, formalization scope, project mapping, risk, validation needs, and applicability state.
- The cache remains ignored and no production or release inputs change.
- Issue #62 links the research screen to current code, test, assumptions, and acceptance procedure.

## Review outcome

Catalog search found no OpenAI Math result that directly supports the project's finite noisy range estimation, covariance assumptions, finite-precision DSP, nonlinear TDOA solver, voxel path algorithms, or sampled-point-cloud plane and corner detection. Four nearby results are recorded as NOT_APPLICABLE. This is a catalog-level screen, not proof verification or engineering validation.

The branch advanced from the initial review HEAD e9f5c24c127f55f9aa367584cad805b7c56c6097 to 1fbadbd1d50518c95178945b92009fadd839122b during the task. The project map was refreshed for the current Structural Guide spatial index and plane-patch geometry path. This integration changed documentation only; it did not change production source or build files.
