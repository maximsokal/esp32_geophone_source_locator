# A1 console on P2.18 and P2.35

This profile shares the existing A1 ground. PocketBeagle P2.18 receives from
ESP32 GPIO40. PocketBeagle P2.35 transmits to ESP32 GPIO39. Both UARTs use
3.3 V logic and 115200 8N1. The measurement UART and PRU1 pin assignments
remain independent.

## Electrical acceptance

Keep the signal pair disconnected for the first boot of both new images.
BeagleBoard's A1 cape schematic connects P2.35 to the AM62 GPIO and the
MSPM0 AIN5 net. The vendor MSPM0 ADC emulation selects ADC channel 6 for
AIN5 with VDDA as its reference. This supports use as an analog input on the
reference design. Verify the installed MSPM0 image, and check P2.35 with a
high-impedance probe for voltage, clean edges and contention from reset
through Linux. AIN5 readings then reflect the serial waveform.

### Direct-wire bench test

Use two 1 kΩ series resistors and keep the existing common ground.
Put a removable jumper in each signal path, in series with its resistor.

| Signal path | First capture |
| --- | --- |
| ESP32 GPIO40 TX → 1 kΩ → PB2 P2.18 RX | Jumper open |
| PB2 P2.35 TX → 1 kΩ → ESP32 GPIO39 RX | Jumper closed once qualified as described below |

This is a supervised bench mode. `CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE=y`
leaves GPIO40 floating and configures GPIO39 as RX with both pulls off
from application startup. UART1 receives immediately. It ignores PC input
until it sees a fresh `BeagleBone login: ` prompt from PB2. GPIO40 drives
only when forwarding bytes, then returns to Hi-Z after TX drains. A new
U-Boot or kernel handoff banner, or RX overrun, revokes permission.

1. With both boards off, leave both signal jumpers open and keep the
   common ground connected. Power ESP32 and start the native COM monitor. Verify
   that GPIO39 and GPIO40 are passive with the bench build running.
   Keep the GPIO40 → P2.18 jumper open through PB2 startup.
2. For the first test with both boards powered and stable, close only
   P2.35 → GPIO39 to receive. To capture PB2 from cold, ESP32 must stay
   powered and GPIO39 must already be verified as an input without
   bias. Close the RX-only link before powering PB2 only after confirming
   neither that link nor the existing UART2 wiring feeds its off rail.
   Otherwise connect RX after both rails are stable and accept that early
   output can be missed. The carrier ties PB2 VIN to ESP32_5V. Separating
   power for this test requires controlling that feed and accounting for
   existing UART2 signal paths. On the shared supply, use a controlled PB2
   reset with both rails stable and TX open to capture the boot sequence
   after establishing the RX link.
3. After Linux shows its getty prompt and both rails are stable, close
   GPIO40 → P2.18. If the monitor sent a username while the jumper was open,
   press Ctrl+F12 on the confirmed Linux console to request a fresh prompt.
4. Open GPIO40 → P2.18 before a planned PB2 reset with both rails stable.
   Before powering either board down, resetting ESP32 or unplugging a
   power-carrying cable, open TX first and RX second. Leave ground connected
   until both boards are off. If PB2 has independent power, shut it down
   first, then turn off ESP32. On the shared supply, turn it off once both
   jumpers are open.

The firmware controls the pins after it starts. The series resistors
limit current during contention or a power fault. For power-off isolation,
open the jumpers. This also keeps the UART link open during ESP32 reset,
before the application can make the pins passive.

```powershell
.\tools\run_idf.ps1 -Action build -ProjectPath . -BuildDir .test-build/pb2-debug/esp-direct -Sdkconfig .test-build/pb2-debug/sdkconfig.direct-wire
.\tools\run_idf.ps1 -Action flash -ProjectPath . -BuildDir .test-build/pb2-debug/esp-direct -Port COM4
.\tools\monitor_pb2_logs.ps1
```

The isolated `sdkconfig.direct-wire` is based on the A1 DevKitC v1.1
measurement configuration. Verify the programming COM and board revision
before flashing.

### Minimal protected wiring

Insert one TI TXU0202DCUR (VSSOP-8) in the two existing UART routes. The
interposer also needs two 100 nF ceramic capacitors, one 100 kΩ resistor and
one 47 kΩ resistor. P2.23 and P2.26 are local power and enable taps on the
PB2 side of the interposer. They do not go to ESP32 GPIOs. Keep the two
3.3 V supplies separate and use the existing common ground.

| TXU0202 pin | Connection |
| --- | --- |
| 1 B2 | ESP32 J3.8 GPIO40 TX. Pull up to ESP32 3.3 V with 47 kΩ so the buffer sees UART idle while the GPIO is Hi-Z. |
| 2 GND | Existing common ground. |
| 3 VCCA | PB2 P2.23 `VDD_3V3`, with 100 nF to GND close to pin 3. |
| 4 A2Y | PB2 P2.18 RX. This is the buffered GPIO40 signal. |
| 5 A1 | PB2 P2.35 TX. |
| 6 OE | PB2 P2.26 `nRESET`, with 100 kΩ to GND. This connection only senses reset. |
| 7 VCCB | ESP32 DevKitC J1.1 `3V3`, with 100 nF to GND close to pin 7. |
| 8 B1Y | ESP32 J3.9 GPIO39 RX. This is the buffered P2.35 signal. |

The A1 schematic shows P2.26 connected to the TPS6521903 open-drain
`nRSTOUT`, with an existing 10 kΩ pull-up to PB2 3.3 V (R159). The
100 kΩ OE pulldown keeps OE low if that tap is disconnected. With reset
released, the nominal divider gives 3.0 V at OE. When reset is asserted,
both translator outputs are Hi-Z. The translator's Ioff and VCC isolation
protect the two data paths when either local rail is off. This circuit
requires the three supply/reset taps shown above. Direct wires with only
the UART pins and ground cannot implement power-off and reset isolation.

Before joining A2Y to P2.18, scope P2.26, OE and VCCA during cold start,
Linux reboot and power-down, including ESP32 connected to USB with PB2 off.
Check that OE is low throughout every observed PB2 reset interval and that
A2Y cannot source current while PB2 is off. Check the reverse direction
with ESP32 off. Measure the existing UART2 and shared 5 V paths separately
for back-feed. Then join the two protected UART lines and check 3.3 V
idle-high levels and the absence of false start bits. If a reset does not
assert P2.26 or an off rail rises through another path, the harness has
not passed qualification.

[TI TXU0202 pinout and electrical specifications](https://www.ti.com/lit/ds/symlink/txu0202.pdf)
· [PB2 A1 P2 schematic](https://beagleboard.github.io/antora-docs/pocketbeagle-2/A1/_images/hardware-design/cape-header-p2.png)
· [PB2 A1 PMIC and reset pull-up](https://beagleboard.github.io/antora-docs/pocketbeagle-2/A1/_images/hardware-design/pmic.png)

## PocketBeagle SD card

The U-Boot patch targets BeagleBoard commit
`7d2af1199011f2210a862097c78f1b940e5d2631` of
`v2026.01-am62-pocketbeagle2`. It updates the UART6 pin group shared by
the R5 and A53 device trees. Build with BeagleBoard's
`am62_pocketbeagle2_r5_defconfig` and `am62_pocketbeagle2_a53_defconfig`.
Use the hardware security variant matching the original boot medium. The
HS-FS artifacts are for HS-FS boards. Use a spare SD card with the same
PB2 image for first hardware qualification.

From Linux, mount the card offline. Identify the actual boot partition
containing all three bootloader files and the Linux DTB referenced by the
active extlinux entry. Use that DTB and keep the backup off the card.
`uart6-cape-media.sh` checks artifact hashes, backs up the installed files,
and merges the UART6 overlay into the original kernel DTB before replacing
any file. It does not use a U-Boot DTB as the kernel DTB.

The locally built bundle is under
`.test-build/pb2-debug/PocketBeagle2-A1-UART6`. Its premerged
`k3-am62-pocketbeagle2.dtb` is for the official 2026-02-12 Debian Minimal
image, kernel `6.12.57-ti-arm64-r59`, and `reference-original/` contains
the corresponding stock files. On that image the A1 DTB is
`BOOT/ti/k3-am62-pocketbeagle2.dtb` and extlinux already sets
`console=ttyS2,115200n8 earlycon=ns16550a,mmio32,0x02860000`.
The installer still builds from and backs up the files on the selected card.

```bash
bash PocketBeagle2/boot/uart6-cape-media.sh install \
  "$PB2_BOOT" "$PB2_KERNEL_DTB" "$PB2_BACKUP" "$PB2_ARTIFACTS"

# Restore the original files if needed.
bash PocketBeagle2/boot/uart6-cape-media.sh restore \
  "$PB2_BOOT" "$PB2_KERNEL_DTB" "$PB2_BACKUP"
```

On a trusted working PB2 console, confirm the actual alias and that the
kernel and serial-getty select it. The reference image uses `ttyS2`.

```bash
tr -d '\000' </proc/device-tree/chosen/stdout-path; echo
tr -d '\000' </proc/device-tree/aliases/serial2; echo
cat /proc/cmdline
systemctl status serial-getty@ttyS2.service
```

## ESP32 and Windows monitor

Use the existing A1 firmware configuration with
`CONFIG_PB2_ADC_OWNER_BEAGLE=y`. Preserve the currently installed UART2
pin profile and baud settings. In an isolated sdkconfig select
`CONFIG_ESP_CONSOLE_UART_DEFAULT=y`,
`CONFIG_ESP_CONSOLE_SECONDARY_NONE=y`, and
`CONFIG_PB2_DEBUG_BRIDGE=y`. The target ESP32-S3 N16R8 PSRAM must be
enabled. Build with the project wrapper, then flash through the ESP32
USB-to-UART programming port.

```powershell
.\tools\run_idf.ps1 -Action build -ProjectPath . -BuildDir .test-build/pb2-debug/esp -Sdkconfig .test-build/pb2-debug/sdkconfig
```

In the production app, the build initializes PB2 as ADC owner before
application startup. Both the local seismic probe and start return before
the AD7606 driver, and shutdown only stops a source that was running.
GPIO39/40 remain reserved in the status LED pin mask. Keep the legacy
local AD7606 wiring disconnected and leave external pad JTAG off these
UART pins. The production profile does not change ROM or pad reset states.

Start the Windows capture with the ESP32 bridge ready before powering the
PocketBeagle for a complete capture from SPL. The ESP32 ROM may output its
own boot messages on native USB when the ESP32 itself resets. The
application logs go through UART0. The 64 KiB buffer covers about
5.7 seconds at full UART rate while the USB transfer is stalled. The raw
path has no acknowledgement from the PC, so queued bytes during USB
unplug can also be lost. The PC monitor logs progressively even if the
PocketBeagle stops before login.

The monitor uses the existing Windows Generic Credential
`PocketBeagle2-sudo` for user `debian`. Automatic transmit waits for recognized
Linux prompts. One retry is allowed after the first rejected login, on a
fresh getty prompt. The retry budget resets after successful login, a new
boot or USB reconnect. A reconnect starts passive. If the running Linux
console is silent or the credential has just been corrected, Ctrl+F12
interrupts the current foreground command, requests a fresh prompt, and
rearms login. Use this key only after confirming that PB2 is in Linux.
`-LinuxRunning` requests the same action once on the initial attach.

After diagnostics, the foreground `journalctl --follow` starts from the
time collection began. Overlap with the initial snapshot avoids a gap
between the two reads. Ctrl+C reaches Linux and stops the follower while
the monitor keeps recording the interactive shell. Ctrl+] closes the
monitor. Keep the ESP-IDF monitor on the programming COM and the PB2
console capture on the ESP32 native USB COM.

### Programming and console ports for the bench

The workspace's programming port is `COM4`. Verify it is present and
belongs to the DevKit's USB-to-UART connector. The native USB COM is
identified by USB VID/PID `303A:1001`. Windows can assign it a different COM
number. This query enumerates the ports without opening them.

```powershell
Get-PnpDevice -PresentOnly -Class Ports | Select-Object FriendlyName, InstanceId
$native = @(Get-PnpDevice -PresentOnly -Class Ports |
    Where-Object InstanceId -Match '^USB\\VID_303A&PID_1001(?:&|\\)')
if ($native.Count -ne 1) { throw "Identify this ESP32's native USB COM in Device Manager." }
$pb2Com = [regex]::Match($native[0].FriendlyName, '\bCOM\d+\b').Value
if (-not $pb2Com) { throw "The native USB interface has no COM number." }
if ('COM4' -notin [IO.Ports.SerialPort]::GetPortNames()) { throw "The configured programming COM4 is absent." }
.\tools\run_idf.ps1 -Action flash -ProjectPath . -BuildDir .test-build/pb2-debug/esp -Port COM4
.\tools\monitor_pb2_logs.ps1 -Port $pb2Com
```
