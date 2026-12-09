# Issue #67. PB2 A1 cold-boot qualification, slice A

2026-12-09. Target PB2VA1 / AM6254A. Investigation and offline verification in the existing Ubuntu WSL2 project environment and Windows test runner. Source baseline `12af818492a0905053cedfa4323a89839bed400a`. The approved scope covers baseline evidence and a small extension of the existing ESP32 log analyzer. Boot media, service dependencies, production timing and firmware behavior were left as deployed.

## Boot-stage evidence

Each row preserves its original clock and profile. Times on different rows or dated captures cannot be added or subtracted to estimate the product's cold-boot latency.

| Stage | Evidence | Timing or limit | Qualification |
| --- | --- | --- | --- |
| Power → ROM → R5 SPL → A53 SPL → U-Boot proper | SHA-256 matches for the three historical card copies and stock reference files. Both SPL and U-Boot proper banners embed `2026.01-gef03e3548837`. No capture starts at the PB2 power edge. | Stage durations unknown | `NOT_VERIFIED` |
| U-Boot autoboot and menu | Stock `u-boot.img` contains `bootdelay=0`, `boot_targets=mmc1 mmc0` and `bootmeths=script extlinux efi pxe`. The configured command runs `envboot` then `bootflow scan -lb`. Environment/DT overrides and active countdown on the board are unknown. FAT of the reference image contains `timeout 50`. Under its prompted, unattended extlinux path the configured wait is 5 s. | 5 s reference menu setting. Effective autoboot delay and actual time spent in the menu or boot scan unknown. | Reference verified. Board timing `NOT_VERIFIED`. |
| U-Boot → Linux, load/decompression and console | Reference default points to the 14,670,698-byte `Image.gz` and has initrd commented out. Saved PB2 kernel command line has `earlycon` and `ttyS2,115200n8`. | No synchronized handoff or capture of transmitted bytes. | `NOT_VERIFIED` |
| Linux kernel and userspace | PB2 journal 2026-12-07, `pb2_COM6_2026-12-07_21-16-23.log:5–8`. | Kernel **3.045 s**, userspace **14.822 s**, systemd total **17.868 s**, as reported by the same line. | Historical system startup only. |
| Linux → application | Another historical PB2 journal boot `f5e25571…`, `.test-build/pb2-button/pb2-previous-boots.log:40–61`. Kernel/root visible at 11:24:14, ttyACM0 at 11:24:18, systemd Started at 11:24:19. | Approximately 4 s and 5 s relative to those second-resolution journal lines. `Type=simple` exposes a separate ExecStart marker. | Real historical event order. Exact application readiness `NOT_VERIFIED`. |
| Link ESP32 ↔ PB2 | Current field logs identify the ESP32 USB bridge and a working PB2 file service. Bridge startup is local. No timestamped current-epoch HELLO/ACK pair or UART2 trace was saved. | First successful exchange is bounded above by the file operations establishing Storage ready on that ESP boot. | Actual HELLO count, RPC wait and physical UART timing `NOT_VERIFIED`. |
| PRU and first valid AD7606 frame | Published service handles no-PRU operation and retries preview. A historical standalone hardware run recorded a preview fault. The ESP32 power-on captures used here contain no matched raw ADC frame or independent source/timebase evidence. | No observed first ADC latency. | `NOT_VERIFIED` |
| DSP and durable recording | Storage responses establish a file-service path. Recorded frames, DSP output and correct readback need separate matching sessions. Current code publishes active recording after committed frames. | No measured T0→DSP, first commit or readback. | `NOT_VERIFIED` |
| ESP32 after local services | ESP32 ROM POWERON and captured log timestamps. See replay table. | **17.770–17.830 s** to successful storage-directory initialization. Afterward **0.220–0.230 s** to the remote-generation diagnostic snapshot, **0.430–0.500 s** to UI. | Real historical ESP32 observations. Device cold boot and performance A/B `NOT_VERIFIED`. |

### Versions

Official BeagleBoard Debian 13.3 Minimal image dated 2026-02-12. Cached archive SHA-256 `84966ed33217a3db803a049b16f357575f062a1c591eca88115e4ab5ca4f3bbd`. Read-only `debugfs` against its ext4 root identified Linux `6.12.57-ti-arm64-r59` and `systemd`/`udev` `257.9-1~deb13u1`, including packaged man pages. Historical SSH confirmed Debian 13.3 and the same kernel on PB2. Exact live systemd package and active boot environment remain unobserved. The cached UART6 build uses a different U-Boot revision, `7d2af1199011`. The record of current publication status does not identify the deployed application SHA. ESP32 replays are from the observed older ELF IDs `6e264daf1` and `956eb8e51`.

References: [BeagleBoard image](https://www.beagleboard.org/distros/pocketbeagle-2-debian-13-3-2026-02-12-minimal-v6-12-x-ti), [vendor autoboot](https://github.com/beagleboard/u-boot/blob/ef03e35488377a32cdd4f76d1a03ef7f60c798ef/common/autoboot.c#L455), [vendor extlinux menu](https://github.com/beagleboard/u-boot/blob/ef03e35488377a32cdd4f76d1a03ef7f60c798ef/boot/pxe_utils.c#L1557), [vendor kernel r59 documentation](https://github.com/beagleboard/linux/blob/872aec633adb0a3bbe8de1b36e01b4e0ba30bd5f/Documentation/admin-guide/kernel-parameters.txt).

## The 14.822 s userspace interval

A strict, noninteractive SSH attempt to the documented USB-gadget address `192.168.7.2` timed out before remote commands ran. The retained 14.822 s journal excerpt has no complete per-unit startup times, no critical chain, and no application invocation ID. The available later journal has a different boot ID. Its whole-second timestamps do not reconstruct the earlier critical chain. systemd 257.9 documents that its critical chain tracks unit activation and omits direct-active transitions and some queue behavior. `Type=simple` offers no readiness measurement. [Versioned systemd-analyze manual](https://github.com/systemd/systemd/blob/v257.9/man/systemd-analyze.xml)

| Dependency or event | What is established | Consequence for the first optimization |
| --- | --- | --- |
| `pb2-storage.service` | Published unit is ordered after `local-fs.target` and `sys-kernel-debug.mount`. Its ignored-failure `ExecStartPre` tests and starts the named PRU. No direct `network-online.target` edge. | Measure both the mount/debugfs branch and the PRU pre-start. Preserve filesystem safety and the fallback file service. |
| `bb-symlinks.service` | Enabled in the image. The image service declares ordering after `systemd-modules-load.service`, `local-fs.target` and `multi-user.target`. The journal shows it finishing just before the 17.868 s summary. | The image script enumerates PWM and display symlinks. Its place near the end of the system-wide boot does not identify a predecessor of the application. Inspect effective runtime dependencies and any remaining users. |
| `systemd-networkd-wait-online`, network and USB gadget | Reference `network-online.target.wants` contains `networking.service`, not `systemd-networkd-wait-online.service`. The reference `networking.service` executes `ifup -a` before `network-online.target`. The image enables the USB gadget service and networkd separately. The historical journal reported usb0 carrier after the summary, which is not the PB2 host-side ttyACM data link. | Compare the chains of `pb2-storage.service` and `multi-user.target`. Skip network reordering unless a runtime edge or measured resource contention affects the product endpoint. |
| root fsck, mount and driver discovery | Reference fstab checks root and boot FAT. Historical journal shows one root recovery after prior shutdown and another clean boot. ttyACM enumeration differs across captures. | Keep integrity checks. Report recovery and first boot separately. Inspect udev, actual by-id mapping, USB1 host mode and any device-specific dependencies. |

After a permitted cold run, capture `systemd-analyze --no-pager critical-chain pb2-storage.service multi-user.target`, `systemd-analyze time`, `blame`, `plot`, `systemctl cat pb2-storage.service`, relevant `systemctl show` timestamps, and `journalctl -b -o short-monotonic` with the boot/invocation IDs. Keep reads after the timing run. This is the remaining evidence needed to rank user-space blockers.

## Link, PRU and write paths

- [ESP32 application](../../main/app_startup.c) runs `pb2_remote_fs_refresh` then waits **500 ms** before its next iteration. The `PB2_FS_INFO` request can already be pending while the peer becomes ready. Once a previous probe finishes without success, the explicit sleep adds **0–500 ms nominal** before the next attempt, excluding scheduling. The code does not establish that the phase penalty occurred in a recorded boot.
- [ESP32 storage RPC](../../components/pb2_remote_fs/pb2_remote_fs.c) requests up to **1,500 ms**. [Bridge](../../components/pb2_uart_bridge/pb2_uart_bridge.c) queues while not connected and sends an outstanding RPC once USB and peer conditions hold. Eligible file requests retry after **250 ms**. An already-sent request can enter an additional receipt-only wait of up to **1,500 ms** after its first deadline. This preserves uncertain operation outcomes and is separate from waiting for the first unsent INFO. Link loss has a **3 s** heartbeat watchdog, which is not an initial discovery delay. Historical logs have no transaction timing; these are code limits, not measured additions.
- [ESP32 bridge task](../../main/main.c) sends HELLO at start and approximately every **1,000 ms** when the native USB peer has not answered. Link-up/reconnect can trigger another HELLO outside that period. Only an application response with a matching HELLO ACK payload and current identity would timestamp protocol readiness. The PB2 reply header sequence is independent. The USB data path uses ttyACM and cannot be timed as 115200-baud UART; the debug console and legacy physical UART are separate profiles. [Transport protocol](../src/runtime/pipeline.cpp)
- [PB2 storage service](../src/runtime/storage_service.cpp) immediately attempts open, retries an unavailable TTY on a **250 ms** schedule, and polls with **2 ms** timeout once open. Preview/retry work is started asynchronously and can coexist with file service. A failed preview is retried after **1 s**, and PRU command timeout defaults to **2 s**. Kernel module discovery, actual PRU start and preview are different events. The existing `PB2_LINK` and `PB2_STATUS` telemetry landed in 12af8184 and publishes at five-second intervals when supported by the peer. It can assist later bench validation. Older captured firmware cannot produce those counters, and periodic snapshots are too coarse to measure the first event exactly. Hardware backend and correct frame ordering/timebase must corroborate a preview because it is buffered and decimated and playback also uses a PRU clock tag. [Pipeline](../src/runtime/pipeline.cpp)
- The ESP32 generation is published after the storage manager, recorder setup, active-object restoration and recovery query succeed for the same connection. UI checks generation on a **100 ms** sleep loop. The recorded MEM_RUNTIME is a diagnostic snapshot taken after publication, so it may follow UI. Actual write readiness uses a matching successful START/ACTIVE with committed frames. STOP, readback and late `SHUTDOWN_SAFE` after read-only remount are separate functional checks.

## Replay check

Use `python tools/analyze_boot_responsiveness.py <esp32-log> --json` offline. The existing top-level UI acceptance and exit codes retain their meaning. The optional `pb2_storage` report uses ESP32 log-prefix times in milliseconds and ROM reset boundaries. `OBSERVED` means the four listed ESP32 observations were coherent in one boot. It certifies no PB2 T0, Linux readiness, raw ADC, DSP or write. The original analyzer emits no PB2 stage report on the same inputs.

| Log, 2026-12-09 | Local services | Storage directory | Remote-generation log | Interactive UI | Classification |
| --- | ---: | ---: | ---: | ---: | --- |
| 11:11:02 | 3,122 ms | 20,892 ms | 21,122 ms | 21,392 ms | `OBSERVED` |
| 12:06:43 | 3,125 ms | — | — | — | `INCOMPLETE` after missing UART data |
| 13:26:54 | 3,022 ms | 20,852 ms | 21,072 ms | 21,282 ms | `OBSERVED` |

The independent pytest expectations specify timestamps and deltas directly. Negative controls cover missing ROM boundary, mixed boots, truncated logs, wrong order and missing remote confirmation. Physical A/B and the issue's median ≤12 s/max ≤15 s criterion remain `NOT_VERIFIED`.

## Conditional optimization order

1. Confirm the active extlinux path from a common PB2 rail/receive-only trace. If the stock 5 s wait is active, reducing it to a **2 s** positive window gives **3 s** nominal gain in that stage. Confirm safe default and recovery under the candidate. Test normal entry and separate authorized recovery on the actual U-Boot console. The stock autoboot default is already zero. Revisit only if the active environment or DT adds a measured delay, with independent recovery preserved.
2. A/B kernel console volume if the trace shows writes delaying kernel or process start. At 115200 baud, 8N1 uses approximately **0.087 s per 1,000 serialized bytes**. This is wire time, not guaranteed boot gain. Retain diagnostics, early failure capture and recovery access.
3. Measure the application critical chain. Change one demonstrated unnecessary wait, beginning with an optional network or initialization dependency only if it delays application readiness. Expected gain is **unknown** until the affected edge and overlap are timed. Preserve fsck, storage, USB and networking behavior.
4. If transport traces show sleep-bound discovery, wake the existing INFO loop when the current peer becomes available and keep its periodic fallback. The nominal avoidable phase is **up to 500 ms** per relevant sleep. Only test an earlier HELLO or earlier Linux TTY retry if their own traces show missed opportunities. Their nominal single-period ceilings are **1,000 ms** and **250 ms**. These windows overlap with each other and the RPC deadline. Keep generation checks and receipt/retry semantics.
5. Evaluate earlier PRU start and concurrent work only after measuring the first raw valid sample and ensuring exclusive capture ownership, supported clock/ABI, correct order and absence of dropped frames. Expected gain is **unknown**. Investigation of faster SD, kernel/initramfs, Falcon Mode or another distribution awaits evidence after the simple candidates.

All candidate gains remain hypotheses until compared on one A1, identical card, firmware, power and readiness oracle. Include every attempt, and separately test no-sensor startup, three-channel workload, data readback, networks, recovery and safe shutdown.
## Verification record

Windows PowerShell 5.1, Python 3.13.7, pytest 9.0.1, repository root. Paths below are under the project's ignored `.test-build/issue-67/`.

- RED on unchanged analyzer, `python -m pytest -q --tb=short --basetemp .test-build/issue-67/pytest-red tests/python/test_analyze_boot_responsiveness.py -k pb2_boot`. Exit 1. Seven expected failures on the missing `pb2_storage` report after successful JSON parsing. An additional mixed local/remote test failed on the preliminary implementation, reproducing false local-SD attribution before the correction.
- GREEN `python -m pytest -q --basetemp .test-build/issue-67/pytest-final tests/python/test_analyze_boot_responsiveness.py tests/python/test_boot_responsiveness_hil_runner.py`. Exit 0, **41 passed**, 24.65 s, zero skips. Input logs and their expected results are independent. Tests use pytest parameter IDs and temporary input files, and exercise the actual CLI. [pytest 9.0 parametrization](https://docs.pytest.org/en/9.0.x/how-to/parametrize.html)
- Controlled check in an isolated copied analyzer. Removing the per-boot remote-evidence condition triggered the local-SD assertion, pytest exit 1, one expected failure. The tracked analyzer was unaffected. Log `pytest-mutation.log`.
- Offline A/B used the same three log files before and after, with identical legacy acceptance results. All three runs now have separate PB2 observations or an explicit missing-evidence result. Raw aggregate `esp32-replay-ab.json`.
- Existing Ubuntu WSL2 CTest, from the repo with the unchanged host-debug build for native code from `12af8184`. `ctest --test-dir PocketBeagle2/build/host-debug --output-on-failure -R "^pb2_(pty_tests|storage_runtime_tests|record_first_block|usb_storage_e2e_tests)$"`. Exit 0, **4 passed** in 10.89 s. Includes PTY transport, storage, first-block and virtual USB behavior. Native build products and production source were not changed. Log `ctest-focused.log`.
- `git diff --check` exit 0. No cold-start performance A/B, deployment, flashing or writes to a physical SD. The failed read-only SSH command and historical evidence are recorded above.

## Slice B1. Immediate default

2026-12-09. The owner selected immediate unattended startup. The earlier two-second proposal above is superseded. [One-file extlinux patch](issue-67-extlinux-immediate.patch). This patch passed offline qualification and its first integrated cold A/B for the storage and UI milestones. Physical recovery boot and acquisition/recording qualification remain `NOT_VERIFIED`.

### Effective boot policy and rollback

- From the live board, `chosen/u-boot,version` is `2026.01-gef03e3548837`, Linux is `6.12.57-ti-arm64-r59`, and systemd is `257.9-1~deb13u1`. All three bootloader hashes match the original card archive. Built-in U-Boot `bootdelay=0` and the embedded control DT has no bootdelay override. The candidate keeps this U-Boot policy. Active env was unavailable from Linux. Capture the normal bootflow and any `pxe_label_override` at the U-Boot console before hardware qualification.
- The live mounted file is `/boot/firmware/extlinux/extlinux.conf`. Its sole top-level `menu title` is followed by the timeout directive. At ef03e35, the top-level `T_MENU` case sets prompt to 1 and `T_PROMPT` replaces it in parse order. The normal extlinux boot method passes false to `pxe_process`, so the caller does not force a prompt. With final `prompt 0`, `menu_get_choice` directly selects default. With prompt still enabled, `timeout 0` is unbounded console wait. Keep `prompt 0` after all top-level menu directives. The patch keeps all boot entries and arguments byte-for-byte except the two directives. [Vendor parser](https://github.com/beagleboard/u-boot/blob/ef03e35488377a32cdd4f76d1a03ef7f60c798ef/boot/pxe_utils.c#L1416) · [Boot method](https://github.com/beagleboard/u-boot/blob/ef03e35488377a32cdd4f76d1a03ef7f60c798ef/boot/bootmeth_extlinux.c) · [Menu selector](https://github.com/beagleboard/u-boot/blob/ef03e35488377a32cdd4f76d1a03ef7f60c798ef/common/menu.c#L266)
- Original SHA-256 is `32489a950b6b2c14441b9dbf7ea3a40c592690d61cabedec0d12ea320ee0bfb6`. Candidate SHA-256 is `cae84945099901f88c6a96cb1260ab53d930ef7af5cbb7b8fd8893668a0cd8f6`. Work on a copy with the original hash and keep an independently stored byte-for-byte original outside the SD. With the repo as the working directory, use `patch --batch --fuzz=0 "$copy" PocketBeagle2/boot/issue-67-extlinux-immediate.patch`, where `$copy` is the scratch copy of the actual file, and verify the result hash. Stop if either identity differs.
- Recovery is off-board. After a permitted clean shutdown, use a separate card reader to restore just `extlinux/extlinux.conf` on BOOT from the off-card original, verify the original hash on readback, sync and unmount before boot. The fallback label remains in the recovered configuration. The permanent zero-delay policy requires neither keyboard timing nor a live U-Boot console for this rollback. The restore mechanism was exercised on a regular FAT32 image with the exact captured bytes and path. The original configuration was previously booted on this PB2. No new boot from a physically restored card has been performed.

### Targeted evidence

- RED on the unchanged captured configuration returned effective `(prompt=1, timeout=50, default=microSD (default))`. Pytest exit 1, one expected failure and three negative cases passed. GREEN on the applied patch, 4 passed, exit 0. Negative cases covered `timeout 0` alone, `prompt 0` before `menu title`, and a retained countdown. The Python oracle checks the relevant directive ordering and exact restoration of all other bytes. The board file has no external includes or label-level menu directives.
- The exact `menu_default_choice` and `menu_get_choice` functions from ef03e35 were compiled with a minimal host fixture. Final `prompt 0` selected default and `prompt 1` selected the interactive test branch. This exercises the selector, while the Python configuration test checks how the board directives reach it.
- The reverse patch reproduced the original hash. The independent FAT32 rollback test wrote and read back the candidate at `::/extlinux/extlinux.conf`, then restored and read back the original via the off-image backup. Logs are in `.test-build/issue-67/slice-b1/zero/`.
- Intended gain is up to **5 s at the menu** if the current unattended five-second path is exercised. The first authorized physical A/B is recorded below. Qualification still requires repeatability plus the capture, processing and durable write milestones on an identified external power timebase.

### The USB enumeration-to-ACM gap

Two full monotonic journals saved from actual operation with ESP32. The table reproduces short-monotonic display values, which can show the later ingestion time of early kernel records.

| Event | Boot 6c254604… | Boot de50b70b… |
| --- | ---: | ---: |
| ESP32 VID/PID and descriptor log | 5.899922 | 6.140473 |
| Early `systemd-modules-load` finished | 5.991528 | 6.271411 |
| udev coldplug trigger finished submitting events | 7.396785 | 7.596737 |
| `systemd-udevd` active | 7.815245 | 8.012470 |
| CDC ACM probe reported `ttyACM0` | 10.433704 | 10.492351 |
| usbcore registered the driver | 10.440231 | 10.494417 |
| `pb2-storage.service` Started | 11.249617 | 11.386888 |
| Displayed device log to ACM | **4.533782** | **4.351878** |

The kernel source times from journal JSON correct the early ingestion offset: USB identity at 2.655983/2.914155 s and ttyACM at 10.431727/10.493506 s, respectively. The USB identity-to-TTY gaps are **7.775744/7.579351 s**. The USB host had read the ESP32 identity about 5.159/5.098 s before udev was active, with about 2.616/2.481 s from udev activation to TTY registration. [Kernel source timestamp in journald 257.9](https://github.com/systemd/systemd/blob/v257.9/src/journal/journald-kmsg.c) The logs show no intervening reset or descriptor error for this device. They do not timestamp completion of USB configuration, individual udev work, module insertion or the CDC control transfers, so the second subinterval cannot be attributed to one operation.

The target has `CONFIG_USB_ACM=m` and `cdc-acm.ko.xz`, with no CDC ACM entry in its early modules lists. Its udev rule invokes `kmod load` for a matching MODALIAS. Its coldplug command prioritizes module, block, tpmrm, net, tty and input. USB interface events use the usb subsystem, and the tty event follows driver probe. The installed kernel emits the ttyACM log after successful TTY registration; the board's separate udev local alias then matches VID/PID and interface 00. The existing stable symlink's creation time is unavailable. This establishes a late Linux module/binding path independent of the PB2 application handshake. It does not determine how much of that path was spent in the module loader, worker scheduling, or CDC probe. The ESP32 app logs use a different clock. [Kernel CDC probe](https://github.com/beagleboard/linux/blob/872aec633adb0a3bbe8de1b36e01b4e0ba30bd5f/drivers/usb/class/cdc-acm.c#L1418) · [udev driver rule](https://github.com/systemd/systemd/blob/v257.9/rules.d/80-drivers.rules) · [ESP32-S3 hardware USB console](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32s3/api-guides/usb-serial-jtag-console.html)

A separate later A/B can use the existing `modules-load.d` path to preload `cdc_acm` and compare USB arrival, module-load, tty/udev alias and first HELLO or INFO. Both historical tests already had a kernel TTY before application start by 0.816/0.895 s. Earlier TTY alone has no demonstrated product-ready gain in these runs. If link latency remains on the path, use the installed kernel module/USB tracing and udev event capture to resolve the remaining split. No USB module policy was added in B1.

### Starting pb2-storage before basic.target

On the standalone live boot `local-fs.target` was ready at 9.286 s, `sysinit.target` at 10.119 s and `basic.target` at 10.805 s. The service main process start timestamp was 11.403 s, recorded by systemd at fork for this `Type=simple` unit. The active unit has `DefaultDependencies=yes`. The systemd service defaults add `Requires/After=sysinit.target`, `After=basic.target` and `Conflicts/Before=shutdown.target`. The unit also needs its implicit mount dependencies for `/run/pb2-storage` and `/var/lib/geolocator`, root remount, debugfs for PRU clocks, and has a pre-start remoteproc preparation. Deleting its explicit `After=local-fs.target` would leave the basic-target gate. [systemd.service 257.9](https://github.com/systemd/systemd/blob/v257.9/man/systemd.service.xml) · [systemd.exec 257.9](https://github.com/systemd/systemd/blob/v257.9/man/systemd.exec.xml)

An early unit can be evaluated separately. Retain explicit sysinit, mount/remount, debugfs and shutdown ordering while removing the general basic-target gate from that unit. The observed interval between sysinit and basic is about **0.685 s** on the live boot and **0.694–0.792 s** on the two integrated boots. This is an opportunity for parallel work, contingent on runtime verification and on the TTY/PRU being available when the application needs them. The wider local-fs-to-basic interval is about **1.518 s** on the live boot and would require proving that remaining sysinit predecessors are unnecessary for this service. Keep SSH, USB gadget, Cockpit, storage protection and the PRU ownership rules. Qualification of an early unit needs missing/late device, mount recovery, restart and durable shutdown checks. No unit change was included in B1.
### B1 first physical cold A/B

2026-12-09, same integrated PB2 A1 instrument and ESP32 ELF `956eb8e51` in both runs. The owner confirmed COM6 as the available observation path. Both captures contain an ESP32 ROM `POWERON`, distinct boot IDs, PB2 storage generation and local UI ready. Times are ESP32 log-prefix seconds in each cold run. The PB2 power edge and the exact loader interval were unavailable.

| Observed stage | A, original BOOT | B, immediate default | Gain, A − B |
| --- | ---: | ---: | ---: |
| ESP32 local services | 3.025 s | 3.075 s | −0.050 s |
| PB2 storage directory on ESP32 | 21.315 s | 15.655 s | **5.660 s** |
| PB2 generation snapshot | 21.535 s | 15.905 s | **5.630 s** |
| Interactive TFT/keypad | 21.925 s | 16.125 s | **5.800 s** |

A was captured at 14:44:01 Kyiv time, B at 14:52:43. The accepted B1 patch was the only intentional configuration change between runs. Approved write on the isolated PB2 matched the expected BOOT partition and original `32489a95…` SHA, then file/directory sync and independent readback matched the B1 `cae84945…` SHA. The off-card original is retained. A completed orderly power-off. The separately connected board was shut down normally after the write before reinstalling it in the instrument.

A and B report successful card information and restored storage before UI. These observations establish the first physical reduction in time to interactive device operation for this pair. They do not identify the exact duration of U-Boot or account for the entire difference as menu wait. First current-session HELLO, valid hardware ADC, DSP and durable sample commit were not timestamped by the captured firmware. Repeated acceptance, B full functional workload/shutdown and actual boot after off-board restoration remain `NOT_VERIFIED`. The candidate remains installed.

Unmodified analyzer command: `python tools/analyze_boot_responsiveness.py <captured-log> --json`. The paired comparison consumed its per-boot storage observations. The legacy keypad classification is separate. Full raw logs remain local under `logs/esp32/`, with immutable prefixes and JSON in `.test-build/issue-67/slice-b1/physical-preflight/`. Original physical-run prefix SHA-256 `6106a2886f0990883025903e2a404bc1b99222169415c819ab72e4926c8e295d`. Candidate physical-run prefix SHA-256 `57572f7c7888f325d37ec087448199ead750a8c773c24d701abedcbf41d95753`.

## Slice B2 offline screening

The base unit and normal deploy entry point still select A. The experiment uses two independent files. All four stages used the same B1 `extlinux.conf` with SHA-256 `cae84945099901f88c6a96cb1260ab53d930ef7af5cbb7b8fd8893668a0cd8f6`.

| Variant | `cdc_acm` preload | `pb2-storage` allowed to start before `basic.target` | Offline | Cold PB2 time |
| --- | --- | --- | --- | --- |
| A | Off | No | PASS | Pending comparable B2 baseline |
| B | On | No | PASS | `NOT_VERIFIED` |
| C | Off | Yes | PASS | `NOT_VERIFIED` |
| D | On | Yes | PASS | `NOT_VERIFIED` |

- The matrix ran under WSL Ubuntu with the Debian Snapshot `systemd-analyze` and `libsystemd-shared` amd64 packages at `257.9-1~deb13u1`, matching the PB2 systemd release. The staged unit tree came from the [checksum-verified BeagleBoard Debian 13.3 image](https://www.beagleboard.org/distros/pocketbeagle-2-debian-13-3-2026-02-12-minimal-v6-12-x-ti), with the repository service and enable link, local ARM64 `pb2_node`, existing PRU pre-start file, B1, and standard fstab-generated mount units copied into the staged runtime unit search path. The WSL container excludes the swap generator entry. The staged graph covers the mount and startup transactions. It does not measure actual PID 1 execution, hardware device creation, provisioning or SD behavior.
- In the RED run the A control passed. B failed because its configured preload was missing, and C/D failed on the existing `After=basic.target`. With the candidate files, all four passed. Controlled changes to the module name, the multi-user edge, the shutdown edge and the addition of a hard `ttyACM0.device` dependency were each rejected by the targeted test. The test exercises `systemd-analyze cat-config modules-load.d` and `--recursive-errors=yes --man=no --generators=no verify pb2-storage.service multi-user.target` with the exact manager version and debug unit dumps. C/D retained sysinit, the remount and local-fs ordering, the debugfs request, the root mount, slice and journal dependencies, reverse multi-user activation, and shutdown ordering and conflict. Service settings and commands matched A. [systemd-analyze 257.9](https://github.com/systemd/systemd/blob/v257.9/man/systemd-analyze.xml) · [modules-load.d 257.9](https://github.com/systemd/systemd/blob/v257.9/man/modules-load.d.xml)
- `modprobe --dirname <staged-modules> --set-version 6.12.57-ti-arm64-r59 --show-depends cdc_acm` resolved the real ARM64 `cdc-acm.ko.xz` from the reference image. These results predict a different loading path. Whether the TTY and stable alias arrive earlier depends on the board. Starting after sysinit instead of basic exposes about 0.7–0.8 s of historically observed scheduling opportunity. It cannot establish when PRU, USB exchange, storage, ADC or recording become ready.
- `python -m pytest -q tests/python/test_startup_recovery_contract.py` passed 9 tests. The existing WSL host CTest selection `pb2_storage_runtime_tests|pb2_record_first_block|pb2_usb_storage_e2e_tests` passed 3/3. These check the application contracts and host I/O paths. The ESP32 boot gate continues to require valid storage information and successful restore for the current generation. Its existing timing markers remain the end-to-end comparison. No change to the firmware or analyzer is required.
- To rerun the matrix from the repo, set `PB2_BOOT_STAGE` to the staged Linux root without either trial file and `PB2_SYSTEMD_ANALYZE` to the matching analyzer. Run `python -m pytest -q tests/python/test_pb2_boot_variants_contract.py`. The exact RED, GREEN and mutation outputs are under `.test-build/issue-67/slice-b2/` locally.

### Reversible board trial

Use a separate write authorization for the two rootfs paths below. Before the trial, capture A on the normal instrument using the existing COM6 monitor. Keep the same PB2, B1, microSD, firmware, power, sensor arrangement and recording workload for all variants, with a clean power-off between attempts. Keep a working off-board Linux ext4 access path available in case the USB gadget or SSH is unavailable.

| Repository file | Destination on PB2 | SHA-256 |
| --- | --- | --- |
| `PocketBeagle2/config/pb2-cdc-acm.conf` | `/etc/modules-load.d/pb2-cdc-acm.conf` | `d2ea9af8c154b766631f2f53ae87d03045a5f3f39a97e800a2b82a95ac74b560` |
| `PocketBeagle2/config/20-early-start.conf` | `/etc/systemd/system/pb2-storage.service.d/20-early-start.conf` | `58357deb3b4f36d7a2a10a523f99be345ebefd8e12c92fcbe958fe475d5af77d` |

1. Use the known PB2 SSH host key and record boot ID, `findmnt -T /`, `findmnt -T /boot/firmware`, `lsblk -o NAME,PARTUUID,FSTYPE,MOUNTPOINTS`, SHA-256 of B1 and the effective service. The measured device had rootfs `e74e20f6-03` (ext4) and BOOT `e74e20f6-01` (vfat). Keep the file-state manifest off-card. A starts with both trial paths absent. An existing file, symlink, unexpected directory or different B1 hash requires reconciling the baseline before proceeding.
2. Install the selected files as `root:root` mode `0644`, staging each in a temporary file in its destination directory and verifying SHA-256 before atomic rename. Remove a trial file for the next variant only after verifying the exact installed hash. Sync and independently verify each path's content or absence and B1's hash. The next cold boot picks up the new configuration. After boot, confirm the effective graph with `systemctl show pb2-storage.service` and inspect `journalctl -b -u systemd-modules-load.service`, the kernel source times and the existing readiness logs.
3. To return to A, remove only the two hash-matched trial files and, if created for the trial, the empty service drop-in directory. Sync, check absence and the B1 hash, and shut down normally. If SSH is unavailable, use a separate card reader under Linux to identify and mount the same ext4 partition, then do the same file-level rollback and unmount. A scratch ext4 image passed byte-for-byte trial installation and removal, baseline service readback, and `e2fsck -fn`. The physical reader path and a cold boot after rollback still require verification.
4. For the first block run A/B/C/D and compare TTY, alias/HELLO where observable, successful current-generation storage restore and interactive UI. Keep kernel source and ESP32 log-prefix clocks separate. If TTY moves without a comparable gain in UI readiness, distinguish udev alias, service execution and PRU pre-start from protocol and storage latency using existing logs. Select a default only after repeatable end-to-end gain and functional checks for acquisition, recorded data/readback and safe shutdown. Retain A when evidence is inconclusive. Unobserved hardware ADC, DSP or durable commit timings are `NOT_VERIFIED`.

### First physical B2 block

Same board, B1 and ESP32 ELF `956eb8e51`, with full instrument power cycles. The two sets of timestamps below have independent origins. `Started` is the systemd service activation marker after the PRU pre-start command. First matching HELLO, stable alias creation, valid ADC, DSP and durable recording have no qualified timestamps in these captures.

| Variant | Linux USB identity | Linux ttyACM | Linux sysinit | Linux basic | Linux storage service Started | ESP32 storage directory | ESP32 interactive UI |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| A | 2.954 s | 10.573 s | 10.319 s | 11.077 s | 11.662 s | 16.222 s | 18.372 s |
| B | 2.905 s | 5.952 s | 10.023 s | 10.837 s | 11.590 s | 16.135 s | Cold startup failed |
| C, assembled repeat | Pending | Pending | Pending | Pending | Pending | 16.447 s | 18.447 s |
| D | Pending | Pending | Pending | Pending | Pending | Pending | Pending |

- B registered ttyACM **4.621 s** earlier. The journal records `systemd-modules-load` inserting `cdc_acm` and `systemd-udevd` starting at **7.944 s**, after the kernel registered the TTY. The TTY-to-service interval grew from **1.089 s** to **5.637 s**. The service still waited for the preserved sysinit and basic ordering and ran its PRU pre-start. Its `Started` marker moved **0.073 s** and ESP32 storage directory moved **0.087 s**. The instrumentation does not resolve the stable alias or exact first HELLO. The current code retries opening the configured stable TTY every 250 ms after storage setup, resends a HELLO on the ESP32 one-second heartbeat when disconnected, and retries storage readiness at 500 ms. Existing snapshots cannot establish the measured contribution of these retry paths.
- B completed storage restore, then `ui_init()` returned `ESP_ERR_TIMEOUT` and `app_startup_start_interactive_ui()` aborted via `ESP_ERROR_CHECK`. The subsequent `RTC_SW_CPU_RST` had a live PB2. Its 5.950 s UI timestamp belongs to that warm ESP32 boot. In the checked-out source both callback setters return either success or invalid state, leaving the one-second LVGL lock as the timeout path in `ui_init()`. The trace does not identify the lock owner or establish whether the preload affected the failure. Neither the cold failure nor the warm recovery can establish a B UI win. A and B both reached the Linux power-off target through the normal shutdown request.
- The first C attempt ended after a button shutdown request at 5.870 s. The owner reported the PocketBeagle was disconnected during the initial attempt and requested a fully assembled repeat. An intervening ESP32 `POWERON` reached storage at 15.165 s and UI at 15.645 s. The explicitly requested assembled repeat reached storage at 16.447 s and UI at 18.447 s. The C range includes both faster and slower results than A. The assembled repeat is shown in the table, and the earlier observations remain in the raw capture.

### Input to Issue #68

- Preserve AM6254A USB host and CDC ACM, stable device discovery for ESP32 USB VID/PID `303a:1001` interface 00, and recovery/diagnostic access. The observed 7.58–7.78 s USB identity-to-TTY interval makes driver availability worth measuring. It does not establish that building CDC ACM into the kernel will improve UI readiness.
- Preserve storage root fsck/remount, mount and tmpfiles ordering, the application storage lock, PRU remoteproc/ABI v4 firmware and debugfs clock setup, journaling for diagnosis, and late read-only shutdown acknowledgement. The observed BOOT FAT fsck/mount and tmpfiles branch gated sysinit. Kernel root discovery, data readiness and power-off must each be qualified. Preserve the ESP32 current-generation storage gate.
- Classify the USB gadget, network access and services by product and recovery needs before changing the image. `bb-usb-gadgets` took 6.795 s in the standalone multi-user branch while the app had already started. The 14.822 s historical userspace total is therefore a poor readiness criterion. Cockpit was observed in the basic-target branch, with no direct application dependency in the staged unit. This evidence informs the #68 capability matrix and does not approve removal of either service in #67.

## Event-driven PB2 discovery and UI wake

The trial keeps the same B1 and B2 settings for both builds. After a successful TTY open, the service emits `LINK_OPEN` in the existing `STORAGE_STATUS` V1 frame. On ESP32 the frame triggers the standard HELLO without setting the peer connected. The early storage wake requires a corresponding successful ACK in the current session and RPC generation. The storage worker publishes readiness after valid INFO and successful restore for that generation. The UI task rechecks availability, generation and shutdown before starting. The existing 500 ms and 100 ms waits remain as timeouts. [ESP-IDF 5.5.4 task notification semantics](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32s3/api-reference/system/freertos_idf.html#ulTaskNotifyTakeIndexed)

| Check | Result |
| --- | --- |
| Unmodified PB2 process, open PTY before any HELLO | Zero bytes in 1.251 s |
| Candidate host process launch to receiving `LINK_OPEN` on PTY | 6.1, 6.1 and 5.4 ms before any HELLO |
| RED / GREEN | Both original PTY/USB event checks and the startup notification contract failed on the unchanged code. A delayed announcement following a newer ordinary reply reproduced an extra HELLO and passed after the sequence check. |
| Scoped final CTest / Python | 5/5 PB2 tests, 23/23 startup/VFS/shutdown source checks |
| Compatibility on WSL USB integration test | Old bridge with new storage service and new bridge with old storage service both passed. The baseline objects came from `a28d0fcf`. |
| Oracle controls | Wrong ACK sequence, duplicate announcement and early `peer_connected` mutations were rejected in isolated builds. |
| Cold instrument A/B | One matched pair captured. No end-to-end improvement in this pair. |

The host numbers describe the event path in WSL. On the instrument, compare matched `POWERON` runs with the same board, supply, B1/B2 configuration and workload. Measure ESP32 storage and `interactive_ready` on the same log-prefix clock and keep PB2 kernel/journal events on their own clock. Preserve failed or interrupted runs. A first physical pair screens for a gain, and repeat pairs establish whether that gain clears the baseline variation. Actual FreeRTOS wake latency, ADC, recording durability and target shutdown remain separate physical evidence.

The original installed firmware reported `e479c9d7-dirty`, ESP32 ELF `956eb8e51`, and reached storage at 16.445 s and interactive UI at 18.405 s on COM6. The matching PB2 journal shows ttyACM at 10.167 s, service `Started` at 10.395 s and `basic.target` at 10.549 s on the Linux clock. Linux reached `poweroff.target`. The media contained B1 and the early-service-only B2 profile. This is an installed-firmware reference. The controlled A and B artifacts come from the same `a28d0fcf` base and matching compiler configurations, with the event changes in B. The original `/usr/local/bin/pb2_node` SHA-256 `314f350f…` was backed up and the temporary candidate `634e294c…` independently read back. B1 and the B2 profile hashes matched before and after the authorized binary update.

The ESP32 `factory` region `0x10000`–`0x80ffff` was backed up as 8 MiB (SHA-256 `f6e785b1…`, with the expected original ELF identifier). ESP32 control A (ELF `1a7ff5dd…`) and candidate B (ELF `b71cc0fd…`) passed `esptool 4.12.0 verify_flash`. Independent SSH readback verified PB2 control `7846df9d…` and candidate `634e294c…`. [esptool 4.12.0 app-region operations](https://github.com/espressif/esptool/blob/v4.12.0/docs/en/esptool/basic-commands.rst)

Both matched boots used the assembled instrument and a full power cycle. COM6 identified the expected firmware and `POWERON` in each. The PB2 journals came from the instrument boots and used the same microSD, B1 file, base service and early-service-only B2 drop-in. The CDC ACM preload was absent. The Linux and ESP32 clocks have independent origins.

| Milestone | A | B | B − A |
| --- | ---: | ---: | ---: |
| Linux USB identity | 2.917 s | 2.894 s | −0.024 s |
| Linux ttyACM0 | 10.307 s | 10.668 s | +0.361 s |
| Linux PRU remoteproc running | 10.842 s | 10.798 s | −0.044 s |
| Linux `pb2-storage.service` started | 10.890 s | 10.809 s | −0.081 s |
| ESP32 storage directory | 15.535 s | 15.467 s | −0.068 s |
| ESP32 current-generation storage diagnostic | 15.745 s | 15.677 s | −0.068 s |
| ESP32 `interactive_ready` | 16.015 s | 16.187 s | +0.172 s |
| ESP32 storage directory to `interactive_ready` | 0.480 s | 0.720 s | +0.240 s |

For each boot, COM6 recorded `PB2_SHUTDOWN SAFE` before the power cut and the PB2 journal reached `poweroff.target`. The warm ESP32 reset taken during flash recovery is outside the paired comparison. The pair gives no evidence of an end-to-end speedup. The first successful HELLO, first valid AD7606 sample, processing and durable recording times are `NOT_VERIFIED`. `Card info completed` (15.945 s in A, 16.197 s in B) describes the separate asynchronous diagnostic. B opened its interface before that diagnostic completed.
