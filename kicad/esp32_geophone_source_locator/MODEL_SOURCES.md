# Mechanical PCB model catalog (work in progress)

Non-routable visual catalog, not a manufacturing board. No fabricated pads or copper. Edge.Cuts is a synthetic display carrier; placements are not measured enclosure positions. The schematic and firmware remain unchanged.

## Coverage

20 unique model types, 41 physical placements. Model categories: 1 official library package, 1 layout-derived assembly approximation, 4 dimensioned envelopes, 3 PCB outlines, 11 candidate envelopes. Do not claim complete mechanical fit or manufacturing readiness. Source dimensions, quality and schematic references are in model_manifest.json.

The XIAO assembly was reconstructed from the manufacturer PCB already present in the repository (source blob e6da89e5ac5c150002c689307f5b5aeaf94eb546): 76 separate solids including PCB and 75 package bodies, based on F.Fab geometry and source placement angles. Heights and population variant are not fully verified. Refer to XIAO_nRF54L15_layout.json. The LD1117 TO-220 model is an unmodified KiCad library STEP under CC BY-SA 4.0 with library exception, license retained in 3dmodels/LICENSE-KICAD.md.

## Unmodeled groups

- Status LEDs, resistors, wiring, antenna, enclosure and switches: Physical package, dimensions and quantities must be reconciled against purchased hardware; don't render fictitious loose components.
- AOC940 integrated battery holder and connectors: Exact UPS PCB outline available; holder dimensions, terminal and height not established. Two batteries modeled separately.
- External passive packages and mounting: Which discrete components are externally mounted and exact package sizes remain unverified.

## Detailed CAD acquisition

- Pololu 2808: https://www.pololu.com/product/2808/resources — Manufacturer STEP available; redistribution permission and bytes not verified. Retain original envelope.
- PocketBeagle 2 A1: https://beagleboard.github.io/antora-docs/pocketbeagle-2/A1/02-quick-start.html — Official OpenBeagle CAD link; exact A1 assembled STEP not acquired. GitHub mirror old EVT STEP not substituted.
- XIAO nRF54L15: https://wiki.seeedstudio.com/xiao_nrf54l15_sense_getting_started/ — Original manufacturer PCB in project parsed by blob SHA; layout-derived candidate model generated. Exact manufacturer non-Sense STEP still pending.
- ESP32-S3 DevKitC: https://www.espressif.com/en/support/download/documents/development-board — Official reference PCB available; no matching complete DevKit STEP confirmed in Espressif KiCad library. Clone models not substituted.

Exact purchased products: AOC940 UPS (89 x 42 mm PCB outline, holder height pending), Rozetka LC EMI filter product 584816833 (candidate only; exact geometry unavailable), INA3221 Black Board from Kosmodrom (candidate only). The KLS four-port candidate is a single component, not four jacks. Actual mechanical placement and clearance require measurement. Standard passive models must not duplicate internal components of the purchased modules.
