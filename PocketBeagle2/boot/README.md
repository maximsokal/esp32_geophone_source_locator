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

Do not qualify the two direct wires for independent power or reset. For a
protected harness, the two domains need separate local 3.3 V references and
power-off isolation in both directions. The output to P2.18 must also stay
high impedance until the PB2 reset has released. A translator with Ioff and
VCC isolation, such as TXU0202, provides power-off protection. Its enable
circuit must meet the reset requirement. Its always-enabled configuration
does not establish reset safety. Verify both directions with either board
powered off, and check the existing UART2 and shared 5 V path for leakage
as well. Then confirm UART idle-high and the absence of characters during
power transitions. The approved cable pinout alone does not establish these
conditions.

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
.\tools\run_idf.ps1 -Action flash -ProjectPath . -BuildDir .test-build/pb2-debug/esp -Port COM_UART
.\tools\monitor_pb2_logs.ps1 -Port COM_NATIVE_USB
```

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
Linux prompts. If attaching to a silent shell and Linux is already known
to be running, use `-LinuxRunning` to request one initial Enter. Ctrl+]
closes the monitor. Ctrl+C goes to the Linux shell once confirmed. Keep
the ESP-IDF monitor on the programming COM and the PB2 console capture on
the ESP32 native USB COM.
