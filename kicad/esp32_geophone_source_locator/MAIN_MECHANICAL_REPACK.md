# MAIN perimeter mechanical preview

2026-11-30; reviewed 4cab3176647e8fbad0663b3323ba2e1d54781c39. Transitional legacy SD study only. 40 module/passive XY translations and 2 installed battery translations in mechanical_fit_preview.kicad_pcb. Nine panel footprints and 120 REMOTE/case footprints unchanged. Electrical PCB, schematic, inventory and STEP models unchanged. Cells retain their local positions relative to U308; 0.95 mm modeled holder axial interference unresolved.

Executed independent JS checks on actual inventory and updated board: 171 refs, 42 changed MAIN footprints, 49 module envelopes, 1176 unique pairs with >=3 mm axis separation; installed cells do not overlap other modules except intended UPS projection; cell gap 1.85 mm; six MAIN access corridors without planar component overlap. Four REMOTE corridors retained. 320 x 223.38 mm study area is not an enclosure measurement. Corridors are proxies, not actual plugs or cable bends. No full 3D or native KiCad validation.

Final A1 per #51 excludes U303 after software/HIL and electrical gates. Native PB2 underside microSD extraction and potential internal USB link #5/#54 remain unresolved. No actual enclosure, fasteners, strain relief, thermal/RF or physical measurements verified.

Added regression tests for MAIN gaps, battery alignment, unknown overrides and distinct connector IDs. Full Python suite not executed; independent static JS checks executed before publishing. Native grill-with-docs invocation unavailable; manual review of documented prior study and source, continuation interpreted as approval of bounded mechanical-only MAIN slice.
