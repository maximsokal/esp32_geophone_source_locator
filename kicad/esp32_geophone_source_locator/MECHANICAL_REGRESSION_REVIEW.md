# Mechanical preview regression review

2026-11-30; inspected main `1583bac913441556948a799d354c683aff87ff2e`. Review only, no electrical or mechanical board edits. Related #48, #51 and MECHANICAL_PANEL_REVIEW.md.

## Executed checks

Parsed both complete board files using a quote-aware balanced S-expression scanner (top-level footprint nodes and direct children). Read the actual inventory, contract and repository tree at the same commit. Calculations ran in the isolated JavaScript connector runtime; the Python unittest suite and native KiCad were not executed.

| Check | Result |
|---|---|
| Electrical board references | 167 |
| Inventory references | 167 |
| Preview references | 171 |
| Missing electrical references in preview | 0 |
| Extra preview references | CASE_REMOTE_1 through CASE_REMOTE_4 |
| Distinct preview model paths | 30 |
| Preview model paths missing from Git tree | 0 |
| Changed model transforms compared with electrical board | 120 |
| Position differences relative to electrical inventory | BT1 and BT2 only |
| Recomputed connector obstruction lists matching saved lists | 7/7 |

The 120 transform differences are not automatically defects. The known changes are 116 REMOTE model Z offsets (+2 mm), BT1/BT2 (+1.6 mm), U24 (+5.22 mm) and U306 (+4 mm). They are intentional study transforms that need explicit validation. No claim is made that model file existence proves valid STEP solids.

Recomputed positive-area overlap of same-group inventory envelopes against each saved connector corridor, excluding its owner, with 1e-6 mm axis tolerance:

| Owner | Obstructions |
|---|---|
| J6, J2006, J3006, J4006 | none in 2D |
| J2 | C19, R322, U303 |
| U303 | C19, R323 |
| U308 | U306 |

## Executed fault-injection audit

Four independent in-memory mutations of the actual inventory or contract. Each was rejected by comparison against recomputed obstruction lists; each still passed the existing allowed-status enum check in test_mechanical_fit_preview.py. No files were mutated.

| Mutation | Recomputed mismatch |
|---|---|
| Clear J2 saved obstruction list | J2 |
| Set R9 envelope to [110,250,113,253] | J6 |
| Set U308 corridor to [-30,-30,-5,-18] | U308 |
| Move U303 envelope to [400,400,450,433] | J2 |

This is a demonstrated coverage gap in the status check, not an assertion that the entire existing Python suite ran or that the baseline lists are stale.

## Proposed first test-only implementation slice

Modify only test_mechanical_fit_preview.py (and a focused helper if needed). Reuse activate_vendor_models.spans for direct S-expression children; do not use a regex spanning sibling footprints. Use existing unittest / Python standard library; no CAD dependency for this slice.

1. Assert set equality between inventory and preview references, plus exactly four named case instances. Reject duplicate references. Resolve local model paths under the project root; reject missing files, path traversal, malformed or nonfinite transforms. Reuse validate_step for basic STEP framing and supported shape tokens; distinguish this from actual solid validity.
2. Compute obstruction lists from positive-area intersections, same scope and excluding owner. Validate saved lists exactly (including duplicate detection), not just status strings. Assert that an unobstructed planar corridor is not a physical fit acceptance. Pin the four mutations above; reject invalid rectangle ordering or nonfinite coordinates.
3. Parse direct footprint pose and model offset/scale/rotation. Explicitly check all 165 nonbattery XY poses against inventory (1e-4 mm tolerance); compare BT1 and BT2 to battery study contract. Validate the four case refs/locations and intentional 120 transform differences against the current contract; fail on a silent Z lift, model substitution, angle change or unknown override. Do not assume vertex bounding boxes are exact solids.
4. Add mutation tests for an unlisted extra footprint, missing model, nonbattery XY drift, unexpected Z offset and transform rotation. Use temporary copies/in-memory input; do not modify tracked fixtures.
5. Run `python -m unittest -v test_mechanical_fit_preview test_pcb_assembly_seed` from the KiCad project directory and record the actual result. Verify git diff is restricted to tests/helpers. Do not change source PCB, preview, schematic, pad/nets, or physical dimensions in this slice.

Follow-up slice, separately reviewed: derive envelopes from transformed geometry or native CAD; generate the new MAIN/REMOTE mechanical preview and compare to separately approved fit criteria. The current inventory rectangles are not live solid-derived and do not capture moved model-only offsets, wall openings, or mechanical contact. Final A1 vs transitional BOM remains governed by #51.

## Review references and limits

- KiCad board S-expression format: https://dev-docs.kicad.org/en/file-formats/sexpr-pcb/
- Footprint and model syntax: https://dev-docs.kicad.org/en/file-formats/sexpr-intro/
- KiCad 10 model placement controls: https://docs.kicad.org/10.0/en/getting_started_in_kicad/getting_started_in_kicad.html

The native grill-with-docs and grill-me invocations remain unavailable. This is a manual source/doc review, not completed specialized skill execution. Proposed test implementation is not approved by this document. No native CAD test, electrical synchronization, physical fit or fabrication acceptance claimed.
