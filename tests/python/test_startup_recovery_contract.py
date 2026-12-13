"""Architecture contracts for fast interactive startup and cooperative recovery.

These are source/ordering contracts, not physical startup-time proof. The
<=5 s acceptance target still requires a live board log with the real SD card.
"""

import re
from pathlib import Path

import pytest

from tools.run_host_tests import compiler_from_args, is_msvc, load_msvc_environment, run_command


REPO_ROOT = Path(__file__).resolve().parents[2]
STARTUP = (REPO_ROOT / "main" / "app_startup.c").read_text(encoding="utf-8")
SHUTDOWN = (REPO_ROOT / "main" / "app_shutdown.c").read_text(encoding="utf-8")
RECOVERY = (
    REPO_ROOT / "components" / "object_recovery" / "object_recovery.c"
).read_text(encoding="utf-8")
WORKER = (
    REPO_ROOT / "components" / "object_recovery" / "object_recovery_worker.c"
).read_text(encoding="utf-8")
TASK_CONFIG = (
    REPO_ROOT / "components" / "app_config" / "include" / "app_task_config.h"
).read_text(encoding="utf-8")
WEB_PREPARE = (
    REPO_ROOT / "components" / "web_server" / "web_server_prepare.c"
).read_text(encoding="utf-8")
WEB_ARBITRATION = (
    REPO_ROOT / "components" / "web_server" / "web_status_cache_arbitration.c"
).read_text(encoding="utf-8")
APP_EVENTS = (
    REPO_ROOT / "components" / "app_events" / "include" / "app_events.h"
).read_text(encoding="utf-8")
UI_NAVIGATION = (
    REPO_ROOT / "components" / "ui" / "ui_navigation.c"
).read_text(encoding="utf-8")
UI_HOME = (
    REPO_ROOT / "components" / "ui" / "ui_home.c"
).read_text(encoding="utf-8")


def position(source: str, needle: str) -> int:
    value = source.find(needle)
    assert value >= 0, f"missing source contract marker: {needle}"
    return value


def pattern_position(source: str, pattern: str) -> int:
    match = re.search(pattern, source, flags=re.MULTILINE | re.DOTALL)
    assert match is not None, f"missing source contract pattern: {pattern}"
    return match.start()


def function_section(source: str, signature: str, next_signature: str | None = None) -> str:
    start = position(source, signature)
    if next_signature is None:
        return source[start:]
    end = source.find(next_signature, start + len(signature))
    assert end >= 0, f"missing next function marker: {next_signature}"
    return source[start:end]


def test_full_recovery_is_not_on_interactive_startup_critical_path():
    assert "object_recovery_run();" not in STARTUP

    services = function_section(
        STARTUP,
        "static void app_startup_initialize_services(",
        "void app_startup_run(void)",
    )
    run = function_section(STARTUP, "void app_startup_run(void)")

    service_patterns = [
        r"ESP_ERROR_CHECK\(\s*object_recovery_run_active\(\)\s*\)",
        r"ESP_ERROR_CHECK\(\s*object_store_init\(\)\s*\)",
        r"wifi_manager_start\(\)",
        r"web_server_start\(\)",
        r"ESP_ERROR_CHECK\(\s*ui_init\(\)\s*\)",
        r"keypad_start_event_monitor\(",
        r'app_startup_log_elapsed\(\s*"interactive_ready"',
    ]
    service_positions = [pattern_position(services, pattern) for pattern in service_patterns]
    assert service_positions == sorted(service_positions)

    run_patterns = [
        r"web_server_defer_status_cache_refresh\(\)",
        r"app_startup_initialize_services\(\s*startup_started_ms,\s*&module_policy\s*\)",
        r"power_control_arm_shutdown_button\(\)",
        r'app_startup_log_elapsed\(\s*"startup_total"',
        r"object_recovery_start_background_with_callback\(",
    ]
    run_positions = [pattern_position(run, pattern) for pattern in run_patterns]
    assert run_positions == sorted(run_positions)


def test_interactive_boundary_is_local_ui_plus_keypad_not_network():
    services = function_section(
        STARTUP,
        "static void app_startup_initialize_services(",
        "void app_startup_run(void)",
    )

    ui = pattern_position(services, r"ESP_ERROR_CHECK\(\s*ui_init\(\)\s*\)")
    keypad = position(services, "keypad_start_event_monitor(")
    interactive = pattern_position(
        services,
        r'app_startup_log_elapsed\(\s*"interactive_ready"\s*,\s*startup_started_ms',
    )
    web = position(services, "web_server_start()")
    wifi = position(services, "wifi_manager_start()")

    assert wifi < web < ui < keypad < interactive
    assert "uint32_t startup_started_ms" in services


def test_pb2_boot_screen_waits_for_restored_storage_and_allows_shutdown():
    main = (REPO_ROOT / "main" / "main.c").read_text(encoding="utf-8")
    wait = function_section(STARTUP, "void app_startup_wait_for_remote_ui(void)")
    worker = function_section(STARTUP, "static void app_startup_remote_storage_task(",
                              "void app_startup_stop_remote_storage(void)")
    assert position(main, "app_startup_run();") < position(main, "app_startup_wait_for_remote_ui();")
    assert position(main, "app_startup_wait_for_remote_ui();") < position(main, "app_shutdown_wait_and_run();")
    assert position(worker, "app_startup_restore_remote_storage(&recording)") < position(
        worker, "atomic_store(&s_remote_ui_generation, generation)")
    admission = function_section(STARTUP, "static bool app_startup_remote_ui_admitted(",
                                 "void app_startup_wait_for_remote_ui(void)")
    stopping = function_section(STARTUP, "static bool app_startup_remote_storage_stopping(",
                                "static void app_startup_remote_recovery_complete(")
    assert position(wait, 'ui_boot_set_stage("POCKETBEAGLE STORAGE...")') < position(wait, "ui_init()")
    assert position(wait, "app_startup_remote_ui_admitted(generation)") < position(wait, "ui_init()")
    assert "pb2_remote_fs_available()" in admission
    assert "generation == atomic_load(&s_remote_ui_generation)" in admission
    assert "generation == pb2_uart_bridge_rpc_generation()" in admission
    assert "!app_startup_remote_storage_stopping()" in admission
    assert "power_control_is_shutdown_requested()" in stopping


def test_pb2_startup_waits_on_notifications_with_periodic_fallback():
    worker = function_section(STARTUP, "static void app_startup_remote_storage_task(",
                              "void app_startup_stop_remote_storage(void)")
    wait = function_section(STARTUP, "void app_startup_wait_for_remote_ui(void)")
    capture = position(worker, "const uint32_t generation = pb2_uart_bridge_rpc_generation()")
    assert position(worker, "app_startup_set_remote_waiter(&s_remote_storage_waiter, xTaskGetCurrentTaskHandle())") < capture
    assert capture < position(worker, "pb2_remote_fs_refresh(")
    publish = position(worker, "atomic_store(&s_remote_ui_generation, generation)")
    wake = position(worker, "app_startup_wake_remote_waiter(&s_remote_ui_waiter)")
    assert publish < wake < position(worker, "ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500))")
    assert position(worker, "app_startup_set_remote_waiter(&s_remote_storage_waiter, NULL)") < position(worker, "vTaskDeleteWithCaps(")
    register_ui = position(wait, "app_startup_set_remote_waiter(&s_remote_ui_waiter, current_task)")
    check_ui = position(wait, "app_startup_remote_ui_admitted(generation)")
    assert register_ui < check_ui < position(wait, "ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100))")
    assert position(wait, "app_startup_set_remote_waiter(&s_remote_ui_waiter, NULL)") < position(wait, "ulTaskNotifyTake(pdTRUE, 0)")
    assert "xTaskNotifyStateClear" not in wait


def test_background_recovery_status_is_visible_without_reentering_boot_ui():
    assert "APP_EVENT_STORAGE_RECOVERY_STARTED" in APP_EVENTS
    assert "APP_EVENT_STORAGE_RECOVERY_FINISHED" in APP_EVENTS

    run = function_section(STARTUP, "void app_startup_run(void)")
    startup_total = pattern_position(
        run,
        r'app_startup_log_elapsed\(\s*"startup_total"',
    )
    status_started = position(
        run,
        "APP_EVENT_STORAGE_RECOVERY_STARTED",
    )
    worker_start = position(
        run,
        "object_recovery_start_background_with_callback(",
    )
    assert startup_total < status_started < worker_start

    callback = function_section(
        STARTUP,
        "static void app_startup_background_recovery_complete(",
        "static void app_startup_initialize_core(void)",
    )
    status_finished = position(
        callback,
        "APP_EVENT_STORAGE_RECOVERY_FINISHED",
    )
    cache_enable = position(
        callback,
        "web_server_enable_status_cache_refresh()",
    )
    assert status_finished < cache_enable

    assert "case APP_EVENT_STORAGE_RECOVERY_STARTED:" in UI_NAVIGATION
    assert "context->storage_recovery_active = true;" in UI_NAVIGATION
    assert "context->storage_recovery_failed = false;" in UI_NAVIGATION
    assert "case APP_EVENT_STORAGE_RECOVERY_FINISHED:" in UI_NAVIGATION
    assert "context->storage_recovery_active = false;" in UI_NAVIGATION
    assert "context->storage_recovery_failed = event_value != ESP_OK;" in UI_NAVIGATION

    assert "UI_I18N_KEY_HOME_CHECKING_STORAGE" in UI_HOME
    assert "UI_I18N_KEY_HOME_STORAGE_INCOMPLETE" in UI_HOME
    assert "UI_I18N_KEY_HOME_NAVIGATION" in UI_HOME


def test_web_archive_cache_waits_for_background_recovery_completion():
    callback = function_section(
        STARTUP,
        "static void app_startup_background_recovery_complete(",
        "static void app_startup_initialize_core(void)",
    )
    run = function_section(STARTUP, "void app_startup_run(void)")

    assert "web_server_enable_status_cache_refresh()" in callback
    assert "app_startup_background_recovery_complete" in run
    assert "object_recovery_start_background_with_callback(" in run

    assert "web_status_cache_arbitration_set_refresh_enabled(false)" in WEB_PREPARE
    assert "web_status_cache_arbitration_set_refresh_enabled(true)" in WEB_PREPARE
    assert "web_status_json_objects_request_refresh()" in WEB_PREPARE

    reserve = function_section(
        WEB_ARBITRATION,
        "bool web_status_cache_arbitration_try_reserve_refresh(",
        "void web_status_cache_arbitration_finish_refresh(",
    )
    gate = position(
        reserve,
        "if (!web_status_cache_arbitration_refresh_enabled())",
    )
    lock = position(
        reserve,
        "if (!web_status_cache_arbitration_lock(arbitration))",
    )
    assert gate < lock


def test_archive_recovery_releases_storage_between_objects():
    guarded_start = position(RECOVERY, "static esp_err_t object_recovery_check_guarded")
    guarded_end = position(RECOVERY, "esp_err_t object_recovery_run_cooperative")
    guarded = RECOVERY[guarded_start:guarded_end]

    begin = position(guarded, "storage_manager_operation_begin()")
    check = position(guarded, "object_recovery_check_one(")
    end = position(guarded, "storage_manager_operation_end()")
    assert begin < check < end

    cooperative = RECOVERY[guarded_end:]
    assert "object_recovery_collect_ids(" in cooperative
    assert "object_recovery_check_guarded(" in cooperative
    assert "OBJECT_RECOVERY_PROGRESS" in cooperative
    assert "taskYIELD()" in cooperative


def test_directory_census_does_not_hold_guard_during_metadata_loop():
    collect_start = position(RECOVERY, "static esp_err_t object_recovery_collect_ids")
    guarded_start = position(RECOVERY, "static bool object_recovery_should_stop")
    collect = RECOVERY[collect_start:guarded_start]

    assert collect.count("storage_manager_operation_begin()") == 1
    assert collect.count("storage_manager_operation_end()") >= 1
    assert "object_recovery_check_one(" not in collect


def test_background_worker_is_low_priority_psram_shutdown_aware_and_callback_safe():
    assert "APP_TASK_PRIORITY_OBJECT_RECOVERY 1" in TASK_CONFIG
    assert "APP_TASK_STACK_OBJECT_RECOVERY" in TASK_CONFIG
    assert "xTaskCreatePinnedToCoreWithCaps(" in WORKER
    assert "APP_TASK_CORE_SERVICES" in WORKER
    assert "MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT" in WORKER
    assert "OBJECT_RECOVERY_BACKGROUND_START_DELAY_MS" in WORKER
    assert "s_stop_requested" in WORKER
    assert "vTaskDeleteWithCaps(NULL)" in WORKER

    task = function_section(
        WORKER,
        "static void object_recovery_background_task(void *argument)",
        "esp_err_t object_recovery_start_background_with_callback(",
    )
    callback = position(task, "complete_fn(err, complete_context)")
    task_clear = position(task, "s_task = NULL;")
    assert callback < task_clear
    assert "if (!stopped && complete_fn != NULL)" in task


def test_shutdown_stops_recovery_before_lvgl_and_storage_teardown():
    wait_and_run = function_section(SHUTDOWN, "void app_shutdown_wait_and_run(void)")
    stop = position(wait_and_run, "object_recovery_stop_background()")
    ui = position(wait_and_run, "ui_shutdown()")
    storage_phase = position(wait_and_run, "app_shutdown_stop_storage()")
    assert stop < ui < storage_phase

    storage_helper = function_section(
        SHUTDOWN,
        "static void app_shutdown_stop_storage(void)",
        "static void app_shutdown_stop_display(void)",
    )
    storage = position(storage_helper, "storage_manager_shutdown()")
    unmount = position(storage_helper, "sd_card_unmount()")
    assert storage < unmount

@pytest.fixture(scope="module")
def pb2_ui_waiter(tmp_path_factory):
    """Execute the real waiter and startup helper using a deterministic host clock."""
    directory = tmp_path_factory.mktemp("pb2-ui-waiter")
    source = directory / "waiter.c"
    executable = directory / "waiter.exe"
    local_start = function_section(
        STARTUP, "static void app_startup_start_interactive_ui(uint32_t startup_started_ms)\n{",
        "\n}\n",
    ) + "\n}\n"
    remote_start = STARTUP[STARTUP.rindex("\n#if CONFIG_PB2_REMOTE_STORAGE"):]
    source.write_text(r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define CONFIG_PB2_REMOTE_STORAGE 1
#define APP_DISPLAY_ENABLED 1
#define APP_KEYPAD_ENABLED 1
#define ESP_OK 0
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERROR_CHECK(call) do { if ((call) != ESP_OK) exit(86); } while (0)
#define ESP_LOGW(...) ((void)0)
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) ((ms) / 10u)
#define atomic_load(ptr) (*(ptr))
typedef unsigned TickType_t;
typedef int esp_err_t;
typedef void *TaskHandle_t;
static unsigned scenario, attempts, keypad_starts, generation = 1, s_remote_ui_generation = 1;
static uint32_t s_remote_startup_started_ms;
static TaskHandle_t s_remote_ui_waiter;
static bool stopping, unavailable;
static TickType_t ticks;
static unsigned timeouts, blocking_waits;
static void new_generation(void) { s_remote_ui_generation = ++generation; }
static bool power_control_is_shutdown_requested(void) { return stopping; }
static bool app_startup_remote_storage_stopping(void) { return stopping; }
static bool pb2_remote_fs_available(void) { return !unavailable; }
static unsigned pb2_uart_bridge_rpc_generation(void) { return generation; }
static uint32_t esp_log_timestamp(void) { return ticks * 10U; }
static TickType_t xTaskGetTickCount(void) { return ticks; }
static TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &ticks; }
static void app_startup_set_remote_waiter(TaskHandle_t *slot, TaskHandle_t task) { *slot = task; }
static unsigned ulTaskNotifyTake(int clear, TickType_t interval)
{
    (void)clear;
    if (interval != 0) ++blocking_waits;
    ticks += interval;
    if (ticks >= 1800) exit(99);
    if (scenario == 4 && timeouts >= 2 && ticks >= 20) stopping = true;
    if (scenario == 8 && ticks >= 450) stopping = true;
    if (scenario == 10 && timeouts == 2 && generation == 1 && ticks >= 20) new_generation();
    if (scenario == 12 && ticks >= 30 && unavailable) {
        unavailable = false;
        new_generation();
    }
    if (scenario == 15 && ticks >= 20) stopping = true;
    if ((scenario == 6 || scenario == 9) && unavailable && interval != 0) {
        unavailable = false;
        new_generation();
    }
    return 0;
}
static void vTaskDelay(TickType_t interval)
{
    (void)ulTaskNotifyTake(pdTRUE, interval);
    if (scenario == 3) new_generation();
    if (scenario == 5) stopping = true;
}
static void ui_boot_set_stage(const char *stage) { (void)stage; }
static esp_err_t ui_init(void)
{
    ++attempts;
    printf("attempt %u %u\n", generation, ticks);
    if (((scenario == 1 || scenario == 3 || scenario == 5) && attempts == 1) ||
        ((scenario == 2 || scenario == 4 || scenario == 10) && attempts <= 2) ||
        scenario == 8) {
        ++timeouts;
        return ESP_ERR_TIMEOUT;
    }
    if (scenario == 7) return 1;
    if (scenario == 6) unavailable = true;
    return ESP_OK;
}
static void ui_handle_keypad_event(int key, void *context) { (void)key; (void)context; }
static esp_err_t keypad_start_event_monitor(void (*handler)(int, void *), void *context)
{
    (void)handler;
    (void)context;
    ++keypad_starts;
    printf("keypad %u\n", generation);
    if (scenario == 9) unavailable = true;
    return ESP_OK;
}
static void app_startup_log_elapsed(const char *marker, uint32_t start)
{
    (void)start;
    printf("%s %u\n", marker, generation);
}
static void app_startup_log_success(void) {}
''' + local_start + remote_start + r'''
int main(int argc, char **argv)
{
    if (argc != 2) return 90;
    scenario = (unsigned)atoi(argv[1]);
    if (scenario == 11 || scenario == 12 || scenario == 15) {
        s_remote_ui_generation = 0;
        unavailable = true;
    }
    if (scenario == 13) ++generation;  /* Published storage belongs to an old peer. */
    if (scenario == 14) unavailable = true;
    app_startup_wait_for_remote_ui();
    if (s_remote_ui_waiter != NULL) return 91;
    printf("exit %u %u %u\n", keypad_starts, blocking_waits, ticks);
    return 0;
}
''', encoding="utf-8")
    compiler = compiler_from_args(None)
    assert compiler, "the existing host tests require a native C compiler"
    msvc = is_msvc(compiler)
    flags = ["/nologo", "/std:c11", f"/Fe:{executable}"] if msvc else ["-std=c11", "-o", str(executable)]
    environment = load_msvc_environment(compiler) if msvc else None
    build = run_command([*compiler, *flags, str(source)], cwd=directory, environment=environment)
    assert build.returncode == 0, build.stdout + build.stderr
    return executable


@pytest.mark.parametrize(
    "scenario, generations, keypad_generation, ready_generation",
    [(0, [1], 1, 1), (1, [1, 1], 1, 1), (2, [1, 1, 1], 1, 1),
     (3, [1, 2], 2, 2), (4, [1, 1], None, None), (5, [1], None, None),
     (6, [1], 2, 2), (8, [1, 1, 1, 1], None, None), (9, [1], 1, 2),
     (10, [1, 1, 2], 2, 2)],
)
def test_pb2_ui_waiter_recovers_or_exits_cleanly(
    pb2_ui_waiter, scenario, generations, keypad_generation, ready_generation,
):
    result = run_command([str(pb2_ui_waiter), str(scenario)])
    assert result.returncode == 0, result.stdout + result.stderr
    events = [line.split() for line in result.stdout.splitlines()]
    attempts = [entry for entry in events if entry[0] == "attempt"]
    assert [int(entry[1]) for entry in attempts] == generations
    assert [entry[1] for entry in events if entry[0] == "keypad"] == (
        [] if keypad_generation is None else [str(keypad_generation)]
    )
    assert [entry[1] for entry in events if entry[0] == "interactive_ready"] == (
        [] if ready_generation is None else [str(ready_generation)]
    )
    if scenario in (2, 8):
        recovery_ticks = [int(entry[2]) for entry in attempts[1:]]
        assert all(new - previous >= 100 for previous, new in zip(recovery_ticks, recovery_ticks[1:]))
        assert int(events[-1][2]) > 1
    if scenario == 10:
        assert 20 <= int(attempts[-1][2]) < 100


def test_pb2_ui_waiter_preserves_fatal_unrelated_error(pb2_ui_waiter):
    result = run_command([str(pb2_ui_waiter), "7"])
    assert result.returncode == 86
    assert result.stdout.splitlines() == ["attempt 1 0"]


@pytest.mark.parametrize("scenario", [11, 13, 14])
def test_pb2_ui_opens_without_restored_storage(pb2_ui_waiter, scenario):
    result = run_command([str(pb2_ui_waiter), str(scenario)])
    assert result.returncode == 0, result.stdout + result.stderr
    events = [line.split() for line in result.stdout.splitlines()]
    attempts = [parts for parts in events if parts[0] == "attempt"]
    assert len(attempts) == 1
    assert 0 <= int(attempts[0][2]) <= 1500
    assert sum(parts[0] == "keypad" for parts in events) == 1
    assert sum(parts[0] == "interactive_ready" for parts in events) == 1


def test_pb2_ui_late_storage_fast_path_and_shutdown(pb2_ui_waiter):
    available = run_command([str(pb2_ui_waiter), "12"])
    assert available.returncode == 0, available.stdout + available.stderr
    assert available.stdout.splitlines()[:3] == ["attempt 2 30", "keypad 2", "interactive_ready 2"]

    shutting_down = run_command([str(pb2_ui_waiter), "15"])
    assert shutting_down.returncode == 0, shutting_down.stdout + shutting_down.stderr
    assert shutting_down.stdout.splitlines() == ["exit 0 2 20"]
