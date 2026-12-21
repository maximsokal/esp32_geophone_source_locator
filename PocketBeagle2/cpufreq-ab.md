# PB2 A1 CPU policy (#71)

## Runtime profile

The two systemd units opt the production service into a shared policy.
Bootloader and early kernel frequency selection remain unchanged.
The early unit loads the driver and governors and selects ondemand before
the storage worker starts. After multi-user.target the ready unit creates
/run/pb2-cpu-ready. The worker can now request powersave at the next loop
iteration, including during preview, file browsing and USB disconnect.
No additional polling thread is required.

A validated record start or a new archive calculation requests ondemand
before launching work. The worker keeps it through live localization,
record finalization and result publication. It returns to powersave on
completion or failure. A failed boost rejects the job. A shutdown request
or service exit selects ondemand before final sync. The systemd stop
actions cover OS shutdown. No change to SAFE authorization or CPU limits.

## Installation on PB2 A1

Use the matching production pb2_node and these units together. From the
transferred config directory, on an isolated board with recording inhibited,
verify existing unit files before replacing them. Use the normal orderly
shutdown and boot procedure after enabling. The production updater replaces
the binary and PRU pair separately and preserves these two units.

```bash
sudo install -m 0644 pb2-cpufreq.service pb2-cpu-ready.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable pb2-cpufreq.service pb2-cpu-ready.service
```

After boot, verify all three services and the policy counters.

```bash
systemctl is-active pb2-cpufreq pb2-cpu-ready pb2-storage
journalctl -b -o short-monotonic -u pb2-cpufreq -u pb2-cpu-ready -u pb2-storage
grep -H . /sys/devices/system/cpu/cpufreq/policy0/{scaling_governor,scaling_cur_freq,stats/time_in_state}
```

Rollback with recording inhibited and all jobs finished. Disable the two
units and perform an orderly reboot. No live service stop is required.

```bash
sudo systemctl disable pb2-cpu-ready.service pb2-cpufreq.service
```

Confirm the runtime directories have disappeared and the original kernel
policy is active. Use the following manual bench only after rollback.

## Manual comparison without the automatic profile

Do not power a suspect board for this test. Obtain thermal and electrical clearance first. The manual comparison does not change startup settings. Use an authorized, isolated bench with
exclusive control. Keep recording disabled for the entire test including rollback.
Never change policy during acquisition, shutdown or a job. Do not alter wiring,
USB roles, PRU, clocks, limits or the image. Use an approved supply measurement
point and external logging meter. Keep supply, wiring, ambient, peripherals,
service state and USB traffic identical. Do not use unverified INA3221 data.

## Read-only inventory

Use the configured service SSH destination (default `ssh debian@192.168.7.2`).
Run in Bash after normal service readiness. Capture the terminal on the host.

```bash
uname -a
cat /proc/cmdline
grep -E '^CONFIG_CPU_FREQ_(DEFAULT_GOV|GOV_SCHEDUTIL)' "/boot/config-$(uname -r)" ||
  zgrep -E '^CONFIG_CPU_FREQ_(DEFAULT_GOV|GOV_SCHEDUTIL)' /proc/config.gz
for policy in /sys/devices/system/cpu/cpufreq/policy*; do
  echo "$policy"
  (cd "$policy" && grep -H . affected_cpus scaling_{driver,governor,available_governors,available_frequencies,min_freq,max_freq,cur_freq} stats/time_in_state)
done
systemctl is-active pb2-storage.service
systemctl cat pb2-storage.service
sha256sum /usr/local/bin/pb2_node
systemctl list-unit-files | grep -Ei 'cpufreq|cpupower|ondemand|tuned|power-profiles|governor'
grep -rInE 'scaling_governor|cpufreq-set|cpupower|schedutil|GOVERNOR=' /etc/systemd/system /usr/lib/systemd/system /etc/default /etc/init.d /etc/rc.local /etc/udev/rules.d /usr/lib/udev/rules.d 2>/dev/null
journalctl -b --no-pager | grep -Ei 'cpufreq|cpupower|governor|tuned|power-profiles'
```

Check kernel default, command-line override and enabled units in order. Inspect
any matching unit with `systemctl cat UNIT` and its referenced scripts. An empty
grep cannot prove the absence of a later writer. Stop on an unknown or competing
manager, missing residency counters, additional policies or a changed baseline.

## Dynamic policy candidate

The [6.12.57-ti-arm64-r59 board configuration](https://github.com/beagleboard/linux/blob/6.12.57-ti-arm64-r59/arch/arm64/configs/bb.org_defconfig)
builds ondemand as a module. In the [stock Debian Minimal image](https://www.beagleboard.org/distros/pocketbeagle-2-debian-13-3-2026-02-12-minimal-v6-12-x-ti)
(SHA-256 `84966ed33217a3db803a049b16f357575f062a1c591eca88115e4ab5ca4f3bbd`),
`cpufreq_ondemand.ko.xz` is present with matching ARM64 RT vermagic and
no module dependencies. The image defaults to performance and has
`CONFIG_UCLAMP_TASK` disabled. The RT clamp sysctl is therefore absent by
design. Verify the installed kernel and modules independently.

```bash
modinfo -F filename cpufreq_ondemand
grep -E 'CONFIG_(UCLAMP_TASK|CPU_FREQ_GOV_ONDEMAND)' "/boot/config-$(uname -r)"
if test -r /proc/sys/kernel/sched_util_clamp_min_rt_default; then cat /proc/sys/kernel/sched_util_clamp_min_rt_default; fi
```

Missing files mean unknown or unavailable. Do not install another kernel.
The [ondemand governor](https://github.com/beagleboard/linux/blob/6.12.57-ti-arm64-r59/drivers/cpufreq/cpufreq_ondemand.c#L136-L170)
uses sampled load. A [runnable RT task](https://github.com/beagleboard/linux/blob/6.12.57-ti-arm64-r59/kernel/sched/fair.c#L7755-L7760) can request maximum performance under
schedutil even at low average utilization. The earlier 6?60 ms rate-limit
sweep left roughly half the idle interval at maximum frequency. The cause
and physical clock readback remain unconfirmed.

## One authorized pair

Use a test copy of a completed 200000 Hz recording on the normal PB2 archive
path. Calculate source can append results. Save hashes of samples, frozen
geometry, settings and request, build IDs and boot ID. Warm the file cache
equally before both runs. Use the same solved job, full method set and search
volume. Confirm PB2 execution in device logs. A standalone board without a
job client can qualify idle only. Never substitute a phone or ESP-only solve.

Copy [scripts/cpufreq-ab.bash](scripts/cpufreq-ab.bash) to the bench.
Run one command interactively from its directory. The first arm uses the
current governor. The second uses the argument. Record the initial governor,
limits and tunables. Require stock tunables because Linux may reset them on
governor changes. Use only a known baseline and an isolated, attended bench.

- Standalone idle comparison against ondemand
  `bash cpufreq-ab.bash --idle-only ondemand`
- Matched idle and job comparison against ondemand
  `bash cpufreq-ab.bash --archive ondemand`
- Original performance to schedutil pair from performance
  `bash cpufreq-ab.bash --archive schedutil`

Confirm exclusive control before each arm. Keep acquisition inhibited,
monitor external power and record meter timestamps at the markers. Wait
for thermal stability before each five-minute idle window. In archive mode
start **Calculate source** on the saved session at LOAD and type DONE only
after the job finishes. Elapsed window time includes operator latency.

The script loads cpufreq_ondemand only when required and removes it only
if it loaded it. No boot configuration or min/max changes. If the terminal
is lost during a job, the script deliberately leaves the policy alone.
After the job, with the board idle and recording inhibited, restore the
recorded baseline (example below for schedutil only). Check readback and
limits. Remove the module only if this run loaded it and it is unused.

```bash
g=/sys/devices/system/cpu/cpufreq/policy0/scaling_governor
echo schedutil | sudo tee "$g"
cat "$g"
sudo modprobe -r cpufreq_ondemand
```

Save the final `GET /api/localization/runs?job=status` for each new job ID.
Check object/session, state, method timings, skips, results and `elapsed_ms`
(device job time, including orchestration). Record kernel-only time separately
if instrumented. Do not use HTTP acknowledgement or the LOAD window as compute
time. Compare counter deltas per policy, temperatures (millidegrees C), idle
mean W and load energy (integrate V * I over the matched job interval). Repeat
at least three pairs, report spread, meter resolution and ambient temperature.
Reject failed, throttled, stale or different jobs. Keep the original policy if power
savings are within noise, results change or latency exceeds the agreed tolerance.
Report supply, latency and cold-boot results separately from policy selection.
