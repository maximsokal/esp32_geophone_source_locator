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

## Detailed candidate models (third iteration)

- ESP32_S3_DevKitC: 57 colored solids; 44 contact positions derived from official local Espressif footprint; PCB 25.4 x 62.74, WROOM-1 18 x 25.5 x 3.1 per manufacturer. USB-C, BOOT/RESET, LDO and UART bridge simplified positions/heights; N16R8 board revision and header style not physically verified. Antenna overhang included conservatively.
- PocketBeagle2_A1: 84 colored solids; Mechanical approximation based on Rev A documentation: 55 x 35 PCB, 56 x 35 overall, 1.6 PCB, 13.6 maximum height; simplified 2x18 P1/P2, USB-C, SD, debug and ICs. Component positions and connector detail approximate, not original A1 STEP. Manufacturer repository only contains v03 EVT STEP under design/old.
- Pololu_2808_LV: 5 colored solids; Published 0.6 x 0.7 inch outline. Component positions and heights are visual approximations, not original vendor STEP. Original direct URL recorded in vendor CAD registry; not downloaded/redistributed.
- KS0466_Keypad: 12 colored solids; Five switches and connector, approximate placement/cap geometry; overall envelope 68 x 37 x 16 mm from manufacturer.
- DAT378_AD620_candidate: 18 colored solids; DAT378 product confirms two trimmers, AD620 and 7660A, 2.54 mm IO. Candidate 32 x 22 outline and component geometry/positions not exact; no manufacturing holes fabricated.
- AD7606_8CH_candidate: 5 colored solids; Candidate 50 x 50 x 12 8-channel ADC module. IC body, connector banks and regulator schematic-based approximations; actual module connector style/positions pending.
- GY_BMI160: 9 colored solids; Candidate 13 x 18 breakout outline; sensor body and nominal header positions; actual GY-BMI160 revision not measured.
- BMP280_GY6_candidate: 9 colored solids; Generic six-pin BMP/BME mechanical candidate; sensor and contact representations approximate. Main BMP280 and remote BME280 are not assumed electrically identical.
- CJMCU_9548: 18 colored solids; Candidate board 31 x 21; IC body and indicative pad rows only; actual header mapping not asserted.
- PROD589_SD_candidate: 10 colored solids; Retailer SKU candidate 50 x 33, SD socket and SPI header approximate; exact installed full-size vs microSD board not confirmed.
- ILI9341_28_candidate: 13 colored solids; 2.8 inch 240x320 ILI9341 V1.2 confirmed; candidate board 50 x 86 and connector positions not measured. Active area approximates 4:3 2.8 inch diagonal; no fabricated mounting holes.
- INA3221_MCU3221_candidate: 13 colored solids; INA3221 Black Board variant unconfirmed; approximate 32.2 x 38.1 module with three shunts, terminals and I2C header, not exact purchased board.
- AOC940_UPS_5V: 15 colored solids; AOC940 vendor confirms 89 x 42 and two removable 18650 cells. Holder reconstructed as approximate rails, end walls and contacts from nominal 65.15 x 18.35 cells; not a measured mold. Cells remain separate catalog items; no claim of mounting or polarity fit.
- LC_EMI_4A_candidate: 6 colored solids; Similar 50 x 28 LC filter candidate; terminals, inductor and capacitors schematic-based representation. Actual purchased filter geometry pending.
- N1M_enclosure_candidate: 6 colored solids; N1M external size 80 x 54 x 46 mm; generic open-base and lid visualization, wall thickness and bosses not measured; one sample only, enclosure count not inferred.
- PBS33B_button_candidate: 5 colored solids; Candidate PBS-33B panel switch from earlier procurement; 12 mm mounting bore, other dimensions approximate. Actual external switch SKU not confirmed.

22 types, 43 placements. Exact vendor STEP files for PocketBeagle A1 and Pololu are not yet installed. No clone or EVT file substituted. The AOC940 holder, N1M case and switch are approximations, not physical fit acceptance.

## External components and package samples

Added unmodified official KiCad STEP models with upstream blob IDs and license: 5 mm LED, DIN0207 axial resistor, and 0805 capacitor/resistor/LED. 19 LED and 19 resistor instances are package candidates (actual external package unconfirmed); the three 0805 samples are not additional physical parts. Current catalog: 27 types and 84 placements, including 3 package samples. No manufactured PCB or enclosure fit claim.

## Original vendor STEP handoff

See [local STEP instructions](3dmodels/vendor/README.md). Generated fallbacks remain intact until activation. ESP32 base retains 54 bodies without three RF placeholders. EVT is approved for visual use, not exact A1 fit. Initial offsets are provisional.

## Connector accessories

Added 7 original KiCad male/female 2.54 mm connector STEP files with upstream source SHA and license in manifest. Catalog sample row; not asserted installed quantities.

## Removable storage and geophone

Added separate full-size SD and microSD cards with standardized overall dimensions; contacts and notches approximate. Replaced bare geophone cylinder with a seven-body model of can, cap, terminal insulator and contacts (four existing placements use it). No additional fitted media count asserted. U304 is the existing LC EMI filter; a separate RC filter is not identified in the approved schematic.

## Photo-based module corrections

GY-BMI160 now has 7+5 pads and two approximate holes; KS0466 now has one isolated key plus four navigation keys and four 3mm holes. The actual PCB mounting locations are not measured. Source photographs and dimensions are recorded in the manifest.

Added official 2x18 male/female and 1x22 female STEP connector samples (PocketBeagle/DevKit connector lengths); actual fitted part heights still unverified.

## Remaining requested assemblies

Reconstructed six-pin barometer board, LC filter, full-size SD reader and ILI9341 display from product photos or dimension drawing. Display uses MSP2806 reference mechanical dimensions; installed variant and connector detail require verification. U304 is a power-filter module represented by LC candidate; no separate RC assembly identified. Cards and connector samples are separate catalog items. No routing or schematic edits.
