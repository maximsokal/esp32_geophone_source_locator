# Mechanical PCB model catalog (work in progress)

Non-routable visual catalog, not a manufacturing board. No fabricated pads or copper. Edge.Cuts is a synthetic display carrier; locations are not measured enclosure positions. The schematic and firmware remain unchanged.

## Coverage

17 unique model types, 38 physical placements. All are generated dimensional solids, not detailed vendor CAD. Candidate variants are not verified against physical hardware and cannot be used for final fit checks. Source dimensions, quality and schematic references are in model_manifest.json. Generated geometry is original; no external CAD bytes redistributed.

## Unmodeled groups

- UPS 2x18650 5V 15W module and battery holder: Actual UPS/holder variant and assembled dimensions not confirmed.
- AD7606 power filter module: Unknown module geometry.
- LD1117V33 TO-220 and external passives: Existing footprint for regulator; physical assembly and which passives are external require as-built verification.
- Status LEDs, resistors, wiring, antenna, enclosure and switches: Physical package, dimensions and quantities must be reconciled against purchased hardware; don't render fictitious loose components.

## Detailed CAD acquisition

- Pololu 2808: https://www.pololu.com/product/2808/resources — Manufacturer STEP available; redistribution permission and bytes not verified. Retain original envelope.
- PocketBeagle 2 A1: https://beagleboard.github.io/antora-docs/pocketbeagle-2/A1/02-quick-start.html — Official OpenBeagle CAD link; exact A1 assembled STEP not acquired. GitHub mirror old EVT STEP not substituted.
- XIAO nRF54L15: https://wiki.seeedstudio.com/xiao_nrf54l15_sense_getting_started/ — Official page links Sense STEP via GrabCAD; non-Sense model not established. Existing local vendor PCB can be exported separately.
- ESP32-S3 DevKitC: https://www.espressif.com/en/support/download/documents/development-board — Official reference PCB available; no matching complete DevKit STEP confirmed in Espressif KiCad library. Clone models not substituted.

The KLS 4-port candidate contains one component, not four separate jacks. Depth remains an approximation from a related family. The EVE battery envelope uses manufacturer nominal dimensions and a horizontal orientation; not a battery holder model. Main/remote sensor modules and internal ICs are not duplicated. A real electrical board requires verified footprints and actual harness/layout design.
