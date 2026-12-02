# Project mathematical research map

Initial source review was at HEAD e9f5c24c127f55f9aa367584cad805b7c56c6097. Refreshed 2026-12-02 at current HEAD 1fbadbd1d50518c95178945b92009fadd839122b after the branch advanced during this task.

## Current project problems

| Research family | Current implementation and tests | Linked issues | Main assumptions and failure risks |
| --- | --- | --- | --- |
| TDOA and sensor geometry | components/localization/localization.c:431 solves nonlinear TDOA by damped Gauss-Newton. Its likelihood step accounts for the shared-pick covariance at :474-479. Tests include localization_tdoa_test.c, max132_tdoa_oracle_test.c, and max132_invariants_test.c. | #56, #62, #11 | Four to eight sensors, geometry conditioning, speed and timing uncertainty, correlated differences, missing sensors, noise and multiple minima. Exact synthetic fixtures do not establish field accuracy. |
| BLE range geometry and robust fitting | components/nrf_geometry_solver/nrf_geometry_solver.c:445 uses weighted nonlinear least squares, Huber weighting, and covariance calculations. components/nrf_geometry_solver/nrf_geometry_range_offset.c:14 estimates range offset. Host coverage includes nrf_geometry_solver, nrf_geometry_triangles, nrf_geometry_range_offset, and nrf_cs_cycle_geometry_golden tests. | #8, #58, #62, #11 | Pairwise triangle checks do not guarantee a global Euclidean embedding. Noisy ranges need residual-based rejection, not exact equality. Geometry, uncertainty and radio measurements have separate evidence limits. |
| Waveform and robust TDOA | components/localization_extended/localization_xcorr_tdoa.c implements pairwise cross-correlation, closure checks, and fitting. localization_robust.c:304 implements robust localization with minimal-subset consensus and IRLS. Tests are in components/localization_extended/tests/localization_xcorr_tdoa_test.c and localization_robust_test.c. | #9, #55, #56, #62 | Cycle slips, outliers, onset bias, noise, channel-state ownership, and finite sample windows. Synthetic RMS improvement does not prove event timing or SNR improvement. |
| Signal processing | ARCHITECTURE.md:611-620 and components/seismic_dsp/seismic_dsp.c:420-432 identify FIR/IIR, filtering, FFT, and cross-correlation as placeholders. Existing host tests cover current parameter-free stages. | #9, #55, #11 | Do not cite Fourier analysis as evidence for a particular finite-precision filter, onset detector, gap policy, or target workload. |
| Voxel paths and travel-time fields | components/localization_velocity_free/localization_suea.c:431 uses Lazy Theta* over SOLID/UNKNOWN/EMPTY cells. components/localization_extended/localization_eikonal.c:173 implements fast marching. Tests include localization_suea_test.c and localization_eikonal_test.c; the scan-occupancy cross-language fixture is tests/vectors/scan_occupancy_void_scene_v2.bin. | #16, #33, #59, #56 | FREE, OCCUPIED, and UNKNOWN must remain distinct. Results depend on grid size, blocked-cell policy, velocity field, boundary handling, and registration. |
| Rigid registration and coordinate transforms | webui/src/xr/fiducial/rigidRegistration.ts:17 contains a 3x3 SVD and registration logic. webui/tests/xr/fiducialRigidRegistration.test.ts:70-112 covers full/rank-deficient cases and transform behavior. | #35, #36, #45, #62 | Collinearity, reflection, coordinate conventions, scale, frame epochs, outliers, and precision. A matrix theorem does not validate the capture frame or physical tracking. |
| WebXR structural geometry and spatial indexing | webui/src/xr/spatialCellKey.ts:13 packs signed 3D cell coordinates into exact safe integers with a string fallback; webui/src/xr/structuralGuide.ts:375-392 indexes points and builds local plane patches, then combines supported plane intersections into edges and corners. Tests include webui/tests/xr/spatialCellKey.test.ts:6-39, structuralGuide.test.ts:89-145, and structuralPatchInvariance.test.ts:62-142. | #62 | Cell-size and integer-boundary assumptions, point density, normal/position noise, near-parallel planes, finite support, and occupancy evidence affect results. Synthetic rigid-placement fixtures do not establish live scan accuracy. |
| Statistical estimation and ML research | components/localization_extended contains Bayesian localization; architecture documents marginalized velocity/origin time and uncertainty inflation. Issues #10, #42, and #60 cover ML research and optional inference; no trained production model is established in those issues. | #10, #11, #42, #56, #60, #62 | Likelihood assumptions, uncertainty calibration, label independence, dataset leakage, missing channels, and target resource limits. Mathematical guarantees do not establish data quality or field truth. |

The architecture summary is in ARCHITECTURE.md:815-904. The linked issue owners define the active scientific, integration, and evidence boundaries. Read the current issue before reusing historical measurements or plans.

## Pinned source provenance

- Repository: [openai/math](https://github.com/openai/math/tree/3344da59991ed94f9ba711217b29c1d760badfa6)
- Revision: 3344da59991ed94f9ba711217b29c1d760badfa6, observed on main on 2026-12-02.
- Catalog: [CONTENTS.md at the pinned revision](https://github.com/openai/math/blob/3344da59991ed94f9ba711217b29c1d760badfa6/CONTENTS.md)
- Formalization index: [lean/formalization.yaml](https://github.com/openai/math/blob/3344da59991ed94f9ba711217b29c1d760badfa6/lean/formalization.yaml)
- Lean toolchain: 4.34.1.
- Mathlib 4 dependency: [commit d13f23b723b8a846827a245b89c10fc7d3f11612](https://github.com/leanprover-community/mathlib4/tree/d13f23b723b8a846827a245b89c10fc7d3f11612), from the pinned Lake manifest.
- The upstream README describes the collection as raw research data. It reports 730 manuscripts in 375 families, says some results lack formalizations and may have issues, and says about 42% of top-line results are formalized.
- The upstream root license is Apache-2.0. This integration copies no paper text. Check any manuscript's own citation and license instructions before reusing it.
- The upstream Lean README recommends compiling small portions. ComparatorChallenges has its own comparator and export tool requirements. Neither the upstream Lean code nor Mathlib was built as part of this integration.
- Reasoning traces are abridged summaries. Use a manuscript and its proof artifacts for theorem claims.

The ignored local cache is .test-build/math-research-cache/openai-math/3344da59991ed94f9ba711217b29c1d760badfa6/. It contains only CONTENTS.md, lean/formalization.yaml, selected Lean scope notes and toolchain metadata, the Comparator README, and the repository license. No preprint corpus or generated search index is stored in Git.

## Screened OpenAI Math results

These records came from deterministic searches of the pinned catalog and formalization index. They are close by vocabulary, but do not answer an active engineering question. Their state is NOT_APPLICABLE.

### OM-073: Falconer distance conjecture in all dimensions

- Source and family: [family 073 manuscript](https://github.com/openai/math/blob/3344da59991ed94f9ba711217b29c1d760badfa6/preprints/The-Falconer-distance-conjecture-in-all-dimensions-September-23-2026/paper.pdf), OpenAI Math commit 3344da59991ed94f9ba711217b29c1d760badfa6.
- Problem and result: For a compact set in R^d with d at least 2 and Hausdorff dimension greater than d/2, its set of pairwise distances has positive Lebesgue measure.
- Assumptions and limits: A theorem about distance sets of compact fractal sets. It does not characterize finite noisy range measurements, Euclidean distance matrix feasibility, sensor identifiability, or solver conditioning.
- Formal status: lean/docs/073.md states the formalization scope and links Comparator statements. The Lean build and manuscript proof were not audited in this integration.
- Project map: components/nrf_geometry_solver/nrf_geometry_solver.c and issues #8, #58, #62. Issue #62 already records an exact four-node range counterexample and a positive control.
- Engineering application: None identified. Do not use it to claim that pairwise triangle consistency guarantees global geometry.
- Numerical risks: The theorem does not address finite precision, noise, missing ranges, covariance, or residual thresholds.
- Required validation if a future candidate addresses this gap: independent exact/noiseless embeddings, impossible tetrahedra, reflection and degeneracy controls, then separate noisy residual and uncertainty tests. Keep #11 field truth separate.
- Applicability: NOT_APPLICABLE. The set-theoretic conclusion is not a finite sensor geometry condition.

### OM-075: Almost-everywhere Fourier convergence in L log L

- Source and family: [family 075 manuscript](https://github.com/openai/math/blob/3344da59991ed94f9ba711217b29c1d760badfa6/preprints/Almost-everywhere-Fourier-convergence-in-L-log-L-September-23-2026/paper.pdf), OpenAI Math commit 3344da59991ed94f9ba711217b29c1d760badfa6.
- Problem and result: Symmetric Fourier partial sums converge almost everywhere for measurable complex functions on the circle satisfying the stated L log L integrability condition.
- Assumptions and limits: An infinite-sequence convergence theorem for functions on the circle. It gives no finite FFT error, filter design, onset-preservation, gap, or latency bound.
- Formal status: lean/docs/075.md states the formalization scope and links a Comparator statement. No Lean build or proof audit was run.
- Project map: components/seismic_dsp/seismic_dsp.c and ARCHITECTURE.md:611-620; issues #9 and #55. The architecture currently marks FFT and cross-correlation as placeholders.
- Engineering application: None identified for current code.
- Numerical risks: Almost-everywhere convergence over exact mathematical functions does not bound Float32 or Float64 round-off, finite windows, noise, clipping, or chunk boundaries.
- Required validation if future finite-signal work is proposed: independent reference transforms, Float32/Float64 comparisons, impulse and noise fixtures, gaps and chunk changes, onset bias, and target measurements.
- Applicability: NOT_APPLICABLE. The result does not specify a finite-precision signal-processing algorithm.

### OM-379: Logarithmic exponent of finite Fourier transforms

- Source and family: [finite Fourier transform manuscript](https://github.com/openai/math/blob/3344da59991ed94f9ba711217b29c1d760badfa6/preprints/The-logarithmic-exponent-of-finite-Fourier-transforms-November-24-2026/paper.pdf), result family 379, OpenAI Math commit 3344da59991ed94f9ba711217b29c1d760badfa6.
- Problem and result: Asymptotic binary linear gate complexity for exact finite abelian Fourier transforms, under field and root-of-unity conditions.
- Assumptions and limits: Exact arithmetic circuit complexity as transform order grows. It is not a measured runtime or stability result for a fixed embedded FFT.
- Formal status: lean/docs/379.md documents the transform bounds. The same family includes results that remain unformalized, including the lower bound for batched formal polynomial multiplication. No Lean build was run.
- Project map: FFT placeholders in components/seismic_dsp/seismic_dsp.c; issues #9 and #55.
- Engineering application: None identified while the project has no implemented FFT stage.
- Numerical risks: Gate counts do not model floating-point error, memory traffic, target instructions, sensor noise, or end-to-end event timing.
- Required validation if a future FFT implementation is proposed: independent exact or high-precision outputs, precision sweeps, adversarial lengths and inputs, onset checks, and a target benchmark with memory and latency.
- Applicability: NOT_APPLICABLE. The theorem's complexity model does not match the current implementation or acceptance needs.

### OM-380: Strongly polynomial linear programming

- Source and family: [linear programming manuscript](https://github.com/openai/math/blob/3344da59991ed94f9ba711217b29c1d760badfa6/preprints/Strongly-polynomial-linear-programming-November-24-2026/paper.pdf), result family 380, OpenAI Math commit 3344da59991ed94f9ba711217b29c1d760badfa6.
- Problem and result: A strongly polynomial algorithm for linear programming; the catalog abstract also describes convex quadratic programming.
- Assumptions and limits: The Lean scope document describes rational linear programming with rational RAM programs and bit-length bounds. The broader manuscript claims must be checked individually; the formalization note does not establish all claims in the abstract.
- Formal status: lean/docs/380.md lists Comparator statements for the rational LP results. It was not compiled or checked against the full manuscript here.
- Project map: components/localization/localization.c, components/localization_calculate/localization_search_refine.c, and components/localization_velocity_free/localization_suea.c; issues #56, #59, and #62. No matching LP implementation was found in the inspected paths.
- Engineering application: None identified. The current TDOA fit is nonlinear, and SUEA is a grid/path method.
- Numerical risks: Rational bit-complexity and exact LP guarantees do not predict floating-point behavior or PocketBeagle runtime and memory.
- Required validation if an LP reformulation is proposed: prove objective and constraints match, compare against exact rational small-domain oracles, cover degeneracy and bounds, then measure on the actual target.
- Applicability: NOT_APPLICABLE. There is no matching LP problem or formulation in current code.

## Reuse rule

Issue #62 is the durable issue record for theorem applicability and geometry counterexamples. Recheck its current state before using historical plans. A future source moves to APPLICABLE only after a specific current code gap and every theorem assumption are matched. Record rejection reasons and independent counterexamples; do not turn them into algorithm changes without approval.
