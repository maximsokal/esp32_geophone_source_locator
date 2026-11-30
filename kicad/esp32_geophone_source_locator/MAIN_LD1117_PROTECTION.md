# MAIN LD1117 protection and optional thermal envelope

2026-11-30. Reviewed baseline 5afab45e09291add2d52378b63e085409c95469b. U4 original TO-220 STEP 279 Cartesian points; lead minimum Z -9.75, body top 18.775, tab rear PCB Y 99.24. Schematic AD7606_ADC.kicad_sch: AD7606_5V -> U4 -> AD7606_VIO. ST LD1117 Rev38 table 2: RthJC 5, RthJA 50 C/W, operating junction max 125 C. https://www.st.com/resource/en/datasheet/ld1117.pdf

Closed guard below existing relief, outer 14.25 x 8.455 mm, wall 1 mm, floor 2 mm, internal floor Z -11.75, bottom -13.75. Tip clearance 2 mm; lateral nominal minimum 2.0325 mm. Four 12 x 12 x 9 mm feet put ground at Z -15 and guard clearance 1.25 mm. Guard and feet only touch existing base, no attachment mechanism selected. Material, load, stability and solder/wire geometry unverified.

Optional heatsink envelope with 0.5 mm nominal separate dielectric pad and 4 x 4 mm fastener reservation centered on mounting hole; metal never crosses pad plane. Nearest planar reserve R308 1 mm. Live tab at VOUT; actual electrically rated pad and shoulder bushing mandatory if installed. No screw or bushing modeled; no heatsink thermal resistance claimed. Free-air scenario P=(Vin-Vout)*Iout+Vin*Iq, Tj=Ta+P*RthJA. Assumed 5 V, 3.3 V, 10 mA; 12 scenarios from 25 to 800 mA at 40/70 C. Actual VIO current and enclosed ambient must be measured before selecting heatsink. Do not assume datasheet free-air value applies inside case.

Static JS geometric and thermal checks passed, including intentional floor, foot and missing pad mutations; three STEP files generated using existing generator. Regression added but Python suite and native CAD not executed. Electrical PCB and schematic unchanged. Manual review and user approval; native grill unavailable; no user PC access.
