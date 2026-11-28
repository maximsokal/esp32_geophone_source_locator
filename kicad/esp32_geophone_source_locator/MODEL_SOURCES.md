# Mechanical PCB model catalog (work in progress)

This PCB is a non-routable, visual catalog of physical purchased modules, not a manufacturing board. It uses no invented electrical land patterns or tracks; the rectangular Edge.Cuts is a **display carrier only**. Physical placements are not measured. The schematic, firmware and existing ERC settings remain unchanged. Each model is a project-generated, millimetre STEP dimensional solid (not a manufacturer detailed STEP). Source URLs, dimensions, status, reference mappings, and unresolved parts are in model_manifest.json. Generated geometry is original; no third-party CAD files are redistributed in this slice.

## Coverage

11 unique models, 24 physical instances placed. Candidate outlines are explicitly not validated against the actual hardware. No claim of complete 3D coverage or enclosure fit.

## Remaining work

- AD7606 8-channel module: Actual module PCB variant/outline not identified; 50x48 and 50x50 variants exist.
- INA3221 current measurement module: Actual board outline, connectors and revision not confirmed.
- BMP280/BME280 breakout: Main BMP280 and four remote sensor breakout versions and PCB dimensions unconfirmed.
- KLS12-108-8P8C-1x4-2-G/Y-01: Exact 4-port mechanical drawing/pin geometry needs verification; do not substitute four separate jacks.
- REMOTE single RJ45 jack: Exact jack part number and outline unconfirmed.
- UPS 2x18650 5V 15W module and battery holder: Actual UPS/holder variant and assembled dimensions not confirmed.
- EVE INR18650 30P cells: Need exact manufacturer's dimensions rather than nominal designation.
- AD7606 power filter module: Unknown module geometry.
- LD1117V33 TO-220 and external passives: Existing footprint for regulator; physical assembly and which passives are external require as-built verification.
- Status LEDs, resistors, wiring, antenna, enclosure and switches: Physical package, dimensions and quantities must be reconciled against purchased hardware; don't render fictitious loose components.

The full module should replace its internal schematic components in the assembly visualization. A separate electrical PCB can be created only after exact footprint pin geometry and physical board design are confirmed. See also the manufacturer XIAO PCB already under kicad/202004288;XIAO nRF54L15 v1.0_SCH&PCB/.
