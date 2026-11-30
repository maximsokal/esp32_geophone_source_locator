# REMOTE mechanical preview repack

2026-11-30. Study only; not for fabrication. Previous review in #48 (comment 7261996731).

All four REMOTE assemblies use the same canonical XY deltas from the contract (20 moved refs per node), electronics Z +6 mm relative to PCB model origin (previous +2), GEO +2 unchanged. The electrical seed, schematic, MAIN preview and inventory are unchanged. The case north opening is PCB -Y / STEP +Y. The new recipe splits the north wall into four solids, with 20 × 16.1 mm assumed opening and 2.5 mm inner corner web. Original N1M open-base model retained. No lid, supports, wiring or actual plug model claimed.

Executed independent static check of actual source/updated preview in isolated JS: 171 refs, 80 moved remote refs, 4×406 = 1624 envelope pairs, minimum 1.5 mm axis separation, all four access corridors free of planar component overlaps. Actual CadQuery 2.8.0/OCP 7.9.3.1 box-proxy wall boolean: 644 mm³ before, 0 after, valid four segments, remaining north wall volume 5740 mm³. This is not a full STEP assembly check. Python regression tests added; complete repo suite and native KiCad unavailable here (direct clone DNS / no kicad-cli). Physical dimensions remain candidate assumptions. #51 legacy/final A1 policy unaffected.

Regenerate recipe with `node generate_model_recipes.mjs`; verify with `node generate_model_recipes.mjs --check` and run `python -m unittest -v test_mechanical_fit_preview test_pcb_assembly_seed` from this directory. Do not regenerate electrical board from mechanical preview. Native grill-with-docs unavailable; prior documented scope reviewed manually, continuation interpreted as approval of the mechanical-only REMOTE slice.
