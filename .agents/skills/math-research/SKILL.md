---
name: math-research
description: Use for mathematical correctness, numerical stability, floating-point precision, algorithm optimization, geometry, matrices, graph algorithms, signal processing, statistics, optimization, interpolation, coordinate transforms, machine learning, or repeated algorithm failures. Skip unrelated UI, formatting, and routine admin work.
metadata:
  version: "1.0.0"
---

# Mathematical Research

Use this skill only when a task changes or checks mathematical behavior. Read the project map in references/project-map.md before researching this project's algorithms.

## Keep research separate from production

- Treat OpenAI Math as a source of research leads. A paper or Lean formalization does not validate this project's code or hardware behavior.
- Do not add the corpus, Lean, Mathlib, Python science packages, search tools, or network access to production code, dependencies, builds, firmware, or release artifacts.
- Do not clone or download the full corpus. Do not use embeddings, vector stores, paid APIs, or inject a full corpus into context.
- Keep downloaded source files and indexes under .test-build/math-research-cache/. This path is already ignored by Git.
- Use deterministic text search over the pinned catalog. The repository already has rg, so do not add a search utility unless measured limits show it is needed.
- Load only a matching manuscript, its relevant proof files, and needed references. Reasoning traces are summaries, not proofs.

## Pinned source

The reviewed upstream source is [openai/math at commit 3344da59991ed94f9ba711217b29c1d760badfa6](https://github.com/openai/math/tree/3344da59991ed94f9ba711217b29c1d760badfa6), checked on 2026-12-02. Its Lean toolchain is Lean 4.34.1. Its Lake manifest pins Mathlib 4 at commit d13f23b723b8a846827a245b89c10fc7d3f11612. See references/integration-plan.md for provenance and the review.

If the cache is absent, download only CONTENTS.md and lean/formalization.yaml from that exact revision. Download a manuscript or Lean file only after the catalog identifies a candidate. Record any revision change in the project map. Never silently follow main.

## Workflow

1. Inspect the current implementation, callers, tests, architecture, and linked open issues. State the exact mathematical question and the quantities, units, precision, and assumptions involved.
2. Search the pinned CONTENTS.md and formalization.yaml with rg. Search terms should describe the project problem, such as TDOA, trilateration, range geometry, covariance, SVD, signal processing, FFT, graph path, optimization, or floating-point stability.
3. Use CONTENTS.md as an index, not proof. Open only a promising manuscript and relevant Lean scope, source, or ComparatorChallenge files at the pinned revision. Check the manuscript's own citation and license details before reuse.
4. Compare the theorem and proof against the manuscript. Record which assumptions hold in the project, what remains unformalized, and whether the proof was actually built. A formalization listing is not a compiler result.
5. Compare the result with established algorithms and the current implementation. Reject sources that do not match the data model, noise, geometry, objective, finite precision, or target workload.
6. Define independent counterexamples, invariants, and acceptance criteria before proposing code. Use exact or high-precision references where needed, then test finite-precision behavior separately.
7. Review the plan under the active repository workflow and get any approval it requires. Do not implement a research lead before that gate.
8. For approved work, add independent reference calculations and regression coverage, then run the relevant differential, property, numerical-stability, integration, and performance checks. Separate host, target, HIL, and physical evidence.
9. Record the source revision, exact theorem, assumptions, project files and issues, formal status, counterexamples, commands, results, and a status from the registry below.

Search example from the repository root:

    $cache = '.test-build/math-research-cache/openai-math/3344da59991ed94f9ba711217b29c1d760badfa6'
    rg -n -i -C 2 'TDOA|trilateration|range geometry|distance geometry|covariance|SVD|rigid registration|point cloud|plane fitting|cross-correlation|FFT|shortest path|floating-point' "$cache/CONTENTS.md" "$cache/lean/formalization.yaml"

Read only matching entries first. Retrieve a specific manuscript or proof file by its path at the pinned revision only when it can answer the stated question.

## Registry states

Keep formal proof state separate from engineering applicability:

- DISCOVERED: found in an index; theorem and assumptions are not checked.
- REVIEWED: original result and relevant proof scope were read.
- APPLICABLE: exact assumptions match a project gap; this does not authorize implementation.
- NOT_APPLICABLE: record the mismatch and stop using this result for the current problem.
- PROTOTYPED: an independent reference or prototype exists.
- BENCHMARKED: a representative workload was measured with configuration and limits recorded.
- VALIDATED: the approved software acceptance checks passed on the stated revision.
- REJECTED: a counterexample, proof defect, license limit, or measured result rules it out.

Never mark a result VALIDATED because a Lean theorem compiled. Never mark it APPLICABLE from a title or abstract alone. Preserve rejected leads and counterexamples so another agent can reuse the finding.
