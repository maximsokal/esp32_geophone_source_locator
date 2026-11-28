# PocketBeagle 2 Rev A1 (`PocketBeagle2/`)

Independent C++17 / CMake / Ninja / CTest subproject for **BeagleBoard PocketBeagle 2 Revision A1** (`PB2VA1`, TI AM6254A, 4x Cortex-A53, 512 MB LPDDR4, GPU AXE-1-16, PRU0/PRU1, Cortex-M4F), isolated from the root ESP-IDF (`esp32s3`) and `nRF54L15/` (Zephyr/PlatformIO) build graphs. (`config/board_a0.json` is retained as legacy A0 reference.)

## Offline Virtual Verification
```powershell
.\PocketBeagle2\scripts\pb2.ps1 -Action test-all-virtual
```

## PocketBeagle 2 A1 First-Boot Bring-up Sequence (Physical Hardware Only)
> **Note:** Successful offline `fdtoverlay` verification does **not** prove Linux kernel driver binding on the physical board.

1. **Doctor (`PB2: Doctor`):**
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
