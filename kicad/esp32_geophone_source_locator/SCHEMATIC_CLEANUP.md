# KiCad schematic cleanup

ESP32-S3-DevKitC footprint is the unmodified official Espressif KiCad library footprint, Git blob bbf5bab1acfa77b0b5ee4a5488f18a67a7ccfcfe, source https://github.com/espressif/kicad-libraries/blob/main/footprints/Espressif.pretty/ESP32-S3-DevKitC.kicad_mod . License CC BY-SA 4.0 with upstream electronic-design exception; see PCM_Espressif.pretty/LICENSE.md. The 44 physical header pads are retained. No PCB routing is modified.

The ESP32 UART, native USB and boot functions remain on the module; NC markers apply only to external harness wiring in this operational schematic. An optional external UART monitor can be attached for service. Remote USB data pads are likewise not part of the RJ45 harness. GPIO1 is physically occupied by a temporary geophone ADC divider; X301 models only its existing external interface and does not invent internal component values or signal source. Physical verification is still required.

Reference normalization (symbol UUIDs unchanged):

| Sheet | Previous | New |
|---|---|---|
| ESP32-S3 MAIN.kicad_sch | C_WIFI2 | C301 |
| ESP32-S3 MAIN.kicad_sch | C_WIFI1 | C302 |
| remote_sensor_node.kicad_sch | C_BMI1603 | C303 |
| remote_sensor_node.kicad_sch | C_BMI1604 | C304 |
| remote_sensor_node.kicad_sch | C_BMI1602 | C305 |
| remote_sensor_node.kicad_sch | XIAO_nRF54L01 | U301 |
| remote_sensor_node.kicad_sch | #FLG201 | #FLG301 |
| remote_sensor_node.kicad_sch | #FLG202 | #FLG302 |
| geophone_preamps.kicad_sch | C_V-3 | C306 |
| geophone_preamps.kicad_sch | POT_OFFSET2 | RV301 |
| geophone_preamps.kicad_sch | C_V+6 | C307 |
| geophone_preamps.kicad_sch | R_OFFSET_BOTTOM | R301 |
| geophone_preamps.kicad_sch | C_V-2 | C308 |
| geophone_preamps.kicad_sch | C_pump2 | C309 |
| geophone_preamps.kicad_sch | RIN- | R302 |
| geophone_preamps.kicad_sch | C_pump | C310 |
| geophone_preamps.kicad_sch | C_V+3 | C311 |
| geophone_preamps.kicad_sch | RIN-3 | R303 |
| geophone_preamps.kicad_sch | R_BUFFER1 | R304 |
| geophone_preamps.kicad_sch | C_V+4 | C312 |
| geophone_preamps.kicad_sch | RIN+1 | R305 |
| geophone_preamps.kicad_sch | POT_OFFSET1 | RV302 |
| geophone_preamps.kicad_sch | C_V+ | C313 |
| geophone_preamps.kicad_sch | C_V-6 | C314 |
| geophone_preamps.kicad_sch | POT_GAIN1 | RV303 |
| geophone_preamps.kicad_sch | C_V-1 | C315 |
| geophone_preamps.kicad_sch | C_bypass_6 | C316 |
| geophone_preamps.kicad_sch | C_V-7 | C317 |
| geophone_preamps.kicad_sch | R_BUFFER2 | R306 |
| geophone_preamps.kicad_sch | C_V+7 | C318 |
| geophone_preamps.kicad_sch | RIN+ | R307 |
| geophone_preamps.kicad_sch | POT_OFFSET | RV304 |
| geophone_preamps.kicad_sch | C_bypass_2 | C319 |
| geophone_preamps.kicad_sch | C_bypass_1 | C320 |
| geophone_preamps.kicad_sch | C_bypass_4 | C321 |
| geophone_preamps.kicad_sch | RPOWER | R308 |
| geophone_preamps.kicad_sch | C_V-4 | C322 |
| geophone_preamps.kicad_sch | RIN-2 | R309 |
| geophone_preamps.kicad_sch | POT_GAIN | RV305 |
| geophone_preamps.kicad_sch | R_OFFSET_TOP | R310 |
| geophone_preamps.kicad_sch | C_bypass_5 | C323 |
| geophone_preamps.kicad_sch | C_bypass_3 | C324 |
| geophone_preamps.kicad_sch | RIN-1 | R311 |
| geophone_preamps.kicad_sch | C_V+2 | C325 |
| geophone_preamps.kicad_sch | R_OFFSET_BOTTOM3 | R312 |
| geophone_preamps.kicad_sch | R_OFFSET_TOP1 | R313 |
| geophone_preamps.kicad_sch | R_OFFSET_TOP2 | R314 |
| geophone_preamps.kicad_sch | POT_GAIN3 | RV306 |
| geophone_preamps.kicad_sch | RIN+3 | R315 |
| geophone_preamps.kicad_sch | C_bypass_7 | C326 |
| geophone_preamps.kicad_sch | R_OFFSET_TOP3 | R316 |
| geophone_preamps.kicad_sch | RIN+2 | R317 |
| geophone_preamps.kicad_sch | R_OFFSET_BOTTOM2 | R318 |
| geophone_preamps.kicad_sch | POT_GAIN2 | RV307 |
| geophone_preamps.kicad_sch | R_BUFFER3 | R319 |
| geophone_preamps.kicad_sch | R_BUFFER | R320 |
| geophone_preamps.kicad_sch | C_pump1 | C327 |
| geophone_preamps.kicad_sch | C_bypass_8 | C328 |
| geophone_preamps.kicad_sch | C_pump3 | C329 |
| geophone_preamps.kicad_sch | C_V-5 | C330 |
| geophone_preamps.kicad_sch | C_V+5 | C331 |
| geophone_preamps.kicad_sch | POT_OFFSET3 | RV308 |
| geophone_preamps.kicad_sch | R_OFFSET_BOTTOM1 | R321 |
| geophone_preamps.kicad_sch | C_V+1 | C332 |
| geophone_preamps.kicad_sch | C_V- | C333 |
| rj45_remotes.kicad_sch | R_SDA_UP | R322 |
| rj45_remotes.kicad_sch | R_SCL_UP | R323 |
| MAIN_PERIPHERALS_POWER.kicad_sch | POLOLU2808LV1 | U302 |
| MAIN_PERIPHERALS_POWER.kicad_sch | U_SD1—SD_SPI_MODULE_PROD1 | U303 |
| MAIN_PERIPHERALS_POWER.kicad_sch | U_FILTER2 | U304 |
| MAIN_PERIPHERALS_POWER.kicad_sch | U_ENV_MAIN1 | U305 |
