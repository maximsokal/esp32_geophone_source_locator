# PocketBeagle 2 Rev A1 (`PocketBeagle2/`)

Independent C++17 / CMake / Ninja / CTest subproject for **BeagleBoard PocketBeagle 2 Revision A1** (`PB2VA1`, TI AM6254A, 4x Cortex-A53, 512 MB LPDDR4, GPU AXE-1-16, PRU0/PRU1, Cortex-M4F), isolated from the root ESP-IDF (`esp32s3`) and `nRF54L15/` (Zephyr/PlatformIO) build graphs. (`config/board_a0.json` is retained as legacy A0 reference.)

## Offline Virtual Verification
```powershell
.\PocketBeagle2\scripts\pb2.ps1 -Action test-all-virtual
```

The VS Code task **Tests: Virtual Dual Board** (PowerShell action
`test-virtual-dual-board`) and `test-all-virtual` both run the SD restore regression.
It requires ESP-IDF, WSL with GNU nm and ESP-EMU 0.49.0 at the path in
`tools/run_emulator_smoke.py`. Missing dependencies fail the task.

The test boots an isolated pb2-split image with the analog keypad disabled
because its ADC stalls in ESP-EMU. A host pb2_node serves a temporary directory
over the emulated USB-JTAG console and a PTY. The second run waits for the
post-UI storage worker before attaching the peer. Both runs check marker reads,
metadata requests, the restored object ID in ESP32 memory and the published
storage generation. See `.test-build/pb2-sd-emu/*-emu.log` and `*-node.log`.
This exercises software restore without physical USB, microSD or ADC hardware.

See [PB2 CPU policy, installation and rollback](cpufreq-ab.md) for #71.
The installed profile uses powersave while idle or previewing and ondemand
for Linux startup, acquisition through final close, source calculations and shutdown.

## PocketBeagle 2 A1 First-Boot Bring-up Sequence (Physical Hardware Only)
> **Note:** Successful offline `fdtoverlay` verification does **not** prove Linux kernel driver binding on the physical board.

1. **Doctor (`PocketBeagle 2: Doctor`):**
   - Run `.\PocketBeagle2\scripts\pb2.ps1 -Action doctor` over USB/SSH (`192.168.7.2`, user `debian`).
   - Verify `AM6254A` / `4x` Cortex-A53, `remoteproc` (`30078000.pru`), `dtc`, `clpru`, and `/sys/kernel/debug/clk/pruss_*`.
2. **Kernel UIO Configuration (`CONFIG_UIO`, `CONFIG_UIO_PDRV_GENIRQ`, `of_id`):**
   - Ensure target Debian kernel has `CONFIG_UIO` and `CONFIG_UIO_PDRV_GENIRQ` (`y` or `m`).
   - Configure `uio_pdrv_genirq.of_id=generic-uio` in `/etc/modprobe.d/pb2-uio.conf` (or kernel cmdline `extlinux.conf`) so `pb2-pru-shared-uio@30050000` (`compatible = "generic-uio"`) binds cleanly.
3. **Install Overlay (`PB2: Install Overlay`):**
   - Run `.\PocketBeagle2\scripts\pb2.ps1 -Action install-overlay` to preprocess `pb2-a1-ad7606-uart2.dtso` with `k3-pinctrl.h` and stage `/lib/firmware/overlays/pb2-a1-ad7606-uart2.dtbo`.
   - Enable the `.dtbo` in `extlinux.conf` `fdtoverlays`, reboot, and verify `/sys/class/uio/uio*/name` reports `pb2-pru-shared` and `maps/map0/{addr,size,offset}` matches `0x30050000` / `0x8000`.
4. **Deploy (`PB2: Deploy`):**
   - Run `.\PocketBeagle2\scripts\pb2.ps1 -Action deploy` to cross-build `arm64-release` and copy `pb2_node` + `config/board_a1.json`.
5. **Build & Load PRU1 (`PB2: Build PRU` -> `PB2: Load PRU`):**
   - Build `pb2_pru1_ad7606.out` and start `30078000.pru` via `remoteproc` (which powers on `&pruss` before userspace opens `/dev/uioX`).
6. **Smoke Run (`PB2: Run`):**
   - Run `pb2_node --doctor-info --mock-smoke`, then verify physical `uart2` loopback (`P2.02` RX / `P2.04` TX) and `AD7606` signal integrity (`VDRIVE = 3.3 V`) with sole ADC ownership (`CONFIG_PB2_ADC_OWNER_BEAGLE=y`).

## ESP32-S3 data link over native USB

PocketBeagle 2 A1 uses USB1 as host. The ESP32-S3 native USB Serial/JTAG
controller is the CDC device. The binary PB2 protocol carries the existing
preview, localization, geometry and shutdown messages through this port.

| Signal | PocketBeagle 2 A1 | ESP32-S3 |
| --- | --- | --- |
| USB D− | P1.09 | GPIO19 |
| USB D+ | P1.11 | GPIO20 |
| Signal ground | P1.15 | GND |

Use the existing switched supply for the assembled unit. Verify the host
VBUS sensing and any adapter wiring before connecting the USB link. The ESP32
DevKitC native USB connector can feed the instrument's 5 V rail through its
onboard diode. See the [bench power notes](boot/README.md#direct-wire-installation-on-shared-power).
The USB data link replaces the UART1 and UART2 signal connections between the
boards. ESP32 application logs remain on UART0 for a receive-only monitor.
PocketBeagle early boot text remains on its local hardware console.

The ESP-IDF board configuration selects the USB transport and assigns ADC ownership to PocketBeagle.

```ini
CONFIG_PB2_UART_BRIDGE_ENABLE=y
CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG=y
CONFIG_PB2_ADC_OWNER_BEAGLE=y
CONFIG_PB2_REMOTE_STORAGE=y
CONFIG_ESP_CONSOLE_UART_DEFAULT=y
CONFIG_ESP_CONSOLE_SECONDARY_NONE=y
```

With the device enumerated on Linux (`303a:1001`), use its stable
`/dev/serial/by-id/` path as the value of `pb2_node --uart` in the normal
acquisition command. This uses the same Linux byte-stream interface as
`/dev/ttyACM*`. The configured UART baud does not set the USB bus speed.
`pb2_node` retries the selected device path after late enumeration or a
disconnect. The ESP32 repeats HELLO while waiting for the PB2 protocol peer.

In service mode, a decoded ESP32 HELLO starts the live scope history. A
missing device, an open tty alone or an empty HELLO does not start preview.
A quiet connected ESP32 still needs samples. Losing the link stops preview
only. An active recording retains the ADC until its normal stop sequence.
With no active work, the service watches a missing USB path via inotify.
Directory creation, a late symlink and shutdown signals wake the process.
The watchdog retry is 5 seconds. An existing but unusable port, unavailable
watch or missing signal descriptor keeps the 250 ms retry. Preview failures retry
after 1, 2, 4, 8, 16 and then 30 seconds, with one log per fault transition.
A new peer retries immediately. Samples resuming clear the fault.
Run `ctest --test-dir build/host-debug -R 'pb2_idle_hotplug|pb2_preview_|pb2_record_first_block'`
from PocketBeagle2 to check late attachment, retries and recovery.

Preview batches close at 32 selected samples, on a discontinuity, or on
the first transport tick at least 40 ms after the first sample was buffered.
This is a batching target, not a screen latency guarantee. Read the source
rate and integer stride from the wire. For example, 500 Hz targeting 120 Hz
uses stride 4 (125 Hz). A dropped preview packet marks the next packet with
GAP_BEFORE. Preview loss and raw recording loss are separate.

In IDLE, STOPPED and FAULT, PRU1 waits 1024 core cycles between empty
command polls. CONFIGURED and ARMED retain their short poll. This reduces
shared RAM reads. It does not halt PRU1 or establish a power or temperature
reduction. Test the built firmware with
`python -m pytest -q tests/python/test_pru_ad7606_sim.py` from the repository root.

### Recording completion and recovery

STOP reports PB2_FS_IO if the writer fails during finalization. Query the
session again to inspect salvaged frames in an INTERRUPTED recording.
Recovery scans V2 block headers with a bounded 32 KiB buffer. Read errors
and premature EOF inside the measured file size abort the scan before
truncation. A partial last block can still be removed. The scan checks
framing, not sample integrity. Run the host fault tests with
`ctest --test-dir build/host-debug -R 'pb2_(record_close_error|geoseis_v2_tests|pipeline_tests)' --output-on-failure`.

### Archive calculation over USB

During a single calculation the PB2 worker reads the pinned recording in
32 KiB chunks. A successful full scan saves up to 128 V2 decoder positions
in memory. The analysis window resumes from the nearest preceding position,
including timestamp and gap state. These positions expire with the attempt.
Nothing is written to the recording. This optimization does not cache the
ESP32 waveform viewer or files across sessions.

The storage service advertises `PB2_CAP_ARCHIVE_V1` in the CAPABILITIES header.
This requires matching PB2 and ESP32 builds. The capability is independent
of the live preview rate and the ADC owner. A legacy peer leaves it clear.

For an immutable, completed recording, ESP32 writes `archive_input_<attempt>.json`
in the session directory, sends `ARCHIVE_SUBMIT` once and uses `ARCHIVE_POLL`
to reconcile a lost acknowledgement. Each request carries the attempt number
and the session path. The worker reads local `samples.bin` and publishes
`archive_result_<attempt>.json` atomically. ESP32 validates the result and
imports it into the existing run store. Raw samples stay on PB2.

Only one archive worker can run at a time. Recording and calculation exclude
one another. Shutdown waits for the worker before sealing storage. A request
for a different attempt cannot collect the current result. For the wire
format see `components/pb2_protocol/include/pb2_storage_wire.h`. The
`pb2_usb_storage_e2e_tests` CTest exercises the ESP bridge and the native
worker over a pseudo-terminal.

### PocketBeagle microSD storage profile

Run **PocketBeagle 2: Flash production** in VS Code, or run
`powershell.exe -NoProfile -ExecutionPolicy Bypass -File PocketBeagle2/scripts/pb2.ps1 -Action deploy-storage`.
The task updates an existing `pb2-storage.service` installation. It uses SSH as
`debian@192.168.7.2` by default and honors `PB2_USER` and `PB2_HOST`.
The initial SSH check retries transient connection errors for about 30 seconds
while the PocketBeagle USB Ethernet connection comes up after a cold boot.
The configured account needs working noninteractive SSH and permission to run
`sudo`. The task reads the saved Generic Windows credential `PocketBeagle2-sudo`.
Its username must match the SSH user. The password is passed through SSH standard
input without a prompt.

Launch the VS Code task on a standalone PocketBeagle with the ESP32
disconnected. When a reboot is needed, the task stages the artifacts, checks
the saved recording state, requests an orderly Debian reboot and waits for
a new boot ID over SSH. It then checks maintenance again before replacing
the installed files. A running or unfinished recording blocks the reboot
or replacement. For an assembled instrument, use the CLI without
`-MaintenanceAction standalone-reboot` and perform the normal shutdown
and power-on sequence if maintenance is pending.
The worker stays blocked across the reboot while the task checks the saved
recording state, installs and verifies the pair, and starts the service. An interrupted installation can be
recovered by rerunning the same task. If the task reports a verified rollback,
the previous pair is restored and the maintenance guard stays in place.

The task uses the saved `PB2_ESP_TTY` and leaves `/etc/default/pb2-storage`,
including `PB2_RATE`, intact. A successful standalone installation can end in
`UPDATED_ESP32_UNAVAILABLE` when the ESP32 USB interface is absent. With an
attached ESP32, integration passes after a fresh read-only INFO request and
its receipt on the current link. A present interface without that proof
reports `UPDATED_ESP32_STORAGE_UNVERIFIED`. This also covers a USB device
that is enumerated without a usable configured TTY. The installed worker still runs.

Direct CLI calls return 10 for `MAINTENANCE_PENDING`, 12 when the USB host
has no enumerated ESP32 interface, and 13 for unverified storage when ESP32
is detected or USB enumeration cannot be checked. VS Code treats codes 10 and
12 as successful standalone states.
**PocketBeagle 2: Monitor logs** shows `ESP32 USB peer connected` after
HELLO. The deployment verdict uses the storage round trip.
Deployment logs are in `PocketBeagle2/logs/production-*.log` on Windows and
`/var/lib/pb2-production-update/update.log` on the board.
Use **PocketBeagle 2: Flash SD Image** only for initial installation or recovery.
That task destroys the contents of the selected disk.

After building the PB2 host binary and PRU ELF, run the production task tests
on Windows with Ubuntu WSL and `bubblewrap` available:

```powershell
python -m pytest -q tests/python/test_pb2_production_update.py -k "entrypoint or end_to_end"
```

The end-to-end cases launch the command from `.vscode/tasks.json` against an
isolated simulated board. They cover the single-run standalone reboot and
update, CLI deferral, refusal with ESP32 present or a pending recording,
and rollback after a PRU ABI mismatch.
Its fixed ADC profile is ±5 V with oversampling disabled (OS×1). The module
wiring grounds RANGE and OS2–OS0. A remote START accepts these settings
explicitly or uses them when its range and oversampling fields are zero.
START reports active after the first ADC samples are durable on the card.
Use `journalctl -u pb2-storage.service` for recorder and PRU diagnostics.
The systemd shutdown hook confirms that Linux has remounted the filesystem
read-only before informing the ESP32 that it can cut power.

#### Recording preflight

Use the existing passive COM6 monitor at 115200 baud. With diagnostic support
on both boards, `PB2_LINK` and `PB2_STATUS SUMMARY` appear every five seconds.
`PB2_LINK` reports ESP32-side USB/peer state, CRC errors, queue drops and
timeouts. `PB2_STATUS` reports the Linux-side transport, PRU, recorder and DSP.
The status packet is sent only when requested by the ESP32 HELLO feature bit.

- `rate_hz` is the PRU configuration. `adc_frames` counts successful
  four-channel conversions, including those discarded by PRU ring overflow.
  `written` counts disk-committed frames, and `missed` counts PRU deadlines
  separately. `write_Bps` is the mean GEOSEIS growth over the capture duration.
  PRU state 3 is acquiring, 5 is stopped and 6 is fault. DSP trigger totals
  count channel triggers. `loc_count` counts solved locations.
- `sd_errors` counts observed application storage failures. With SSH
  available, use `journalctl -u pb2-storage.service -b` and `journalctl -k -b`
  for recorder and kernel microSD errors. `/sys/class/remoteproc` exposes the
  Linux-side PRU state. `na` marks unavailable measurements.
- `START` follows the first durable samples. `STOP` confirms finalization and
  `ERROR` reports an interrupted or failed recording. `PB2_SHUTDOWN READY`
  precedes `PB2_SHUTDOWN SAFE`, which confirms Linux observed the storage mount
  read-only. The ESP32 power-off line follows under normal shutdown.

ESP32 storage APIs use the same PB2 directory for objects, measurements,
3D scans, and exports. Leave the ESP32 microSD slot empty in this profile.

Hardware references include the [PocketBeagle 2 A1 expansion pinout](https://beagleboard.github.io/antora-docs/pocketbeagle-2/A1/04-expansion.html) and
[ESP32-S3 native USB documentation](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32s3/api-guides/usb-serial-jtag-console.html).
