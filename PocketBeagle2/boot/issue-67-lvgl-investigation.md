# Issue #67 — ESP32 interactive UI startup

Research on `ddad07c9`, separate from the event-based discovery firmware. The temporary trace used the existing 1000 ms interactive LVGL lock timeout.

## What the instrument recorded

All times are ESP32 log-prefix times in seconds. The storage-directory marker covers directory initialization. The current-generation diagnostic follows successful microSD INFO and restore, and is issued just after publication to the UI task. The UI column marks `interactive_ready`, including keypad startup.

| Capture | Storage directory | Current-generation diagnostic | Card info completed | UI | Directory to UI |
| --- | ---: | ---: | ---: | ---: | ---: |
| Matched cold A | 15.535 | 15.745 | 15.945 | 16.015 | 0.480 |
| Matched cold B | 15.467 | 15.677 | 16.197 | 16.187 | 0.720 |
| Previously installed firmware, cold | 16.445 | 16.715 | 16.935 | 18.405 | 1.960 |
| Candidate B, ESP32 reset with PB2 powered | 3.283 | 3.553 | 3.773 | 5.973 | 2.690 |

The four captures show a variable delay. The old firmware and a warm B both show the slow path. The warm B already completed the separate card diagnostic 2.200 s before UI. In matched cold B, UI preceded the card diagnostic by 10 ms. Neither record puts that diagnostic on the UI's dependency path.

In warm B, the `after-https` runtime sample reports zero CPU0 idle time across 1.874 s, with 1.116 s in `nrf_topology`, sampled at priority 5, and 0.143 s in `taskLVGL`, sampled at priority 2. The main task is priority 1 on the same core. The older cold failure also contains missed workflow deadlines during active topology probes. These samples establish CPU0 contention in the warm case. They do not divide the delay into time spent waiting to run, time waiting for the mutex, and time rendering while holding it.

## Error and locking path

- The old B2 `B-cold-com6.log` contains `ESP_ERR_TIMEOUT` in `app_startup_start_interactive_ui` for `ui_init()`, then `abort()` and `RTC_SW_CPU_RST`. The checked-out timeout path is `lvgl_port_lock(1000)` in `components/ui/ui.c:443`. The two callback setters return `ESP_OK` or `ESP_ERR_INVALID_STATE`. The actual ESP32 boot config enables assertions and `CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT`. The startup call in `main/app_startup.c:767` treats the recoverable lock timeout as fatal via `ESP_ERROR_CHECK`. [ESP-IDF 5.5.4 error handling](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32s3/api-guides/error-handling.html#esp-error-check-macro) [ESP-IDF 5.5.4 panic handler](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32s3/api-guides/fatal-errors.html#panic-handler)
- The normal concurrent holder before interactive initialization is `taskLVGL` on CPU0. `esp_lvgl_port` 2.9.0 uses a recursive mutex and holds it across `lv_timer_handler()`, which can render the boot screen and service its display flush. The startup task releases its previous boot-screen lock before trying to enter `ui_init()`. The UI service callbacks return before acquiring the mutex until `runtime_ready`. The PB2 remote-storage profile bypasses the local SDSPI display guard. The old failure logs only the caller backtrace. The actual holder and its occupied interval during that failure remain `NOT_VERIFIED`. [Espressif LVGL port 2.9.0](https://components.espressif.com/components/espressif/esp_lvgl_port/versions/2.9.0/readme)

## Dependencies and a focused next test

- Keep current-generation HELLO/ACK, successful microSD INFO, storage directory initialization, recorder/object state restore, and disconnect/shutdown rechecks. After the gate, `ui_init()` registers service callbacks, loads the NVS locale, creates the first screen and timer under lock, then starts the dispatcher before publishing UI readiness. `interactive_ready` follows keypad startup. These steps preserve callback lifetimes and input ordering.
- Card info, archive recovery, web cache refresh, runtime diagnostics, and topology discovery can run independently of interactive UI. The first three are already asynchronous relative to the UI caller. The PB2 path starts topology, its safety monitor, the pod bridge and the policy task in `main()` before it waits for UI. Topology itself runs asynchronously and shares CPU0. The startup health snapshot runs synchronously on the priority-3 storage worker just after it signals UI. The existing `runtime_observability_request_snapshot()` API is available to defer this work if timing confirms contention. Keep fault diagnostics and the start order of the safety-monitor dependencies. Archive recovery may finish after UI, but keep existing recovery gates on storage actions.
- The host reproduction compiles the unchanged `app_startup_start_interactive_ui()` with the installed ESP-IDF 5.5.4 `ESP_ERROR_CHECK` header and the candidate's generated `sdkconfig.h`. Its injected `ESP_OK` case publishes UI and returns. The injected timeout reaches the panic hook (`0x107`, `ui_init()`, exit 86) and fails the expectation that startup survives without announcing UI readiness. This is a RED for fatal error handling. The physical B2 log independently shows the actual reboot.
- The follow-up TDD slice should force a transient lock timeout in the production startup path, verify no false readiness or reset, verify one initialization after release, and exercise disconnect, generation change and shutdown during recovery. Use the measured bottleneck to pick the minimal ordering change. Recheck physical timing and the current generation for any retry. The historical owner and the scheduler/render split require the target trace before claiming a root-cause fix.

## Temporary ESP32 target trace

An authorized diagnostic application added in-memory timestamps for the existing readiness, lock, and UI operations and printed them after `interactive_ready` or on error. No timings below use the later UART print timestamps. PB2 and the original boot configuration were fixed. The instrumentation was removed from the source tree after building. The instrument used ELF `c5875c71…` for the trace.

| From → to | Cold power-on | ESP32 reset, PB2 still powered |
| --- | ---: | ---: |
| Storage generation publication → UI observes it | 182.342 ms | Exact trace record overwritten |
| Storage diagnostic log → UI and keypad ready (UART clock) | 230 ms | 2530 ms |
| UI initialization entry → LVGL lock attempt | 0.678 ms | 0.175 ms |
| LVGL lock attempt → acquisition | 0.007 ms | 0.007 ms |
| Home construction inside the LVGL lock | 24.471 ms | 21.896 ms |
| Total lock hold by `ui_init()` | 37.396 ms | 24.633 ms |
| `ui_init()` entry → UI and keypad ready | 48.697 ms | 28.235 ms |

Both runs found the mutex free at the initial `ui_init()` attempt. The maximum measured `taskLVGL` handler wall time in the retained windows was 43.896 ms cold and 35.534 ms warm. On the warm run, `ui_generation_observed` followed the boot-stage update by 29 μs and entered `ui_init()` 4 μs later. About 2.5 s elapsed between the generation diagnostic and entry to `ui_init()`. The warm trace did not retain the exact generation publication record. The UART diagnostic at 3.553 s and `interactive_ready` at 6.083 s still give the interval on the same log clock. The card diagnostic completed at 3.763 s, 2.320 s before UI. CPU0 had no idle time in the 2.228 s `after-https` sample and `nrf_topology` used 1.297 s of that window (58.1%). The dominant delay in this reproduction is on the startup path to `ui_init()` under contention. It does not establish the individual cost of the topology worker, the synchronous storage diagnostics, or the PB2 boot-stage update. The historical owner at the one-second lock failure remains unobserved. [ESP-IDF 5.5.4 mutex-owner API](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32s3/api-reference/system/freertos_idf.html#xSemaphoreGetMutexHolder)

After the warm trace, the normal shutdown reached `PB2_SHUTDOWN SAFE`. The verified B ESP32 factory application (ELF `b71cc0fd…`, image SHA-256 `0b7c7e72…`) was restored and independently checked with `esptool 4.12.0 verify_flash`. PB2 remained on the A/B candidate with its original configuration.

Raw COM6 and Linux journals are under `.test-build/issue-67/event-wake/`. The original panic capture is `.test-build/issue-67/slice-b2/B-cold-com6.log`.
