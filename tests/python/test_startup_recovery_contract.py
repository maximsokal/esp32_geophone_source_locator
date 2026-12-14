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
        r"esp_err_t display_result = ui_init\(\)",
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

    ui = pattern_position(services, r"esp_err_t display_result = ui_init\(\)")
    keypad = position(services, "keypad_start_event_monitor(")
    interactive = pattern_position(
        services,
        r'app_startup_log_elapsed\(\s*"interactive_ready"\s*,\s*startup_started_ms',
    )
    web = position(services, "web_server_start()")
    wifi = position(services, "wifi_manager_start()")

    assert wifi < web < ui < keypad < interactive
    assert "uint32_t startup_started_ms" in services


def test_pb2_storage_gates_interactive_ui_until_remote_storage_ready():
    main = (REPO_ROOT / "main/main.c").read_text(encoding="utf-8")
    worker = function_section(STARTUP, "static void app_startup_remote_storage_task(",
                              "void app_startup_stop_remote_storage(void)")
    run = function_section(STARTUP, "void app_startup_run(void)",
                           "void app_startup_wait_for_remote_ui(void)")
    wait = function_section(STARTUP, "void app_startup_wait_for_remote_ui(void)")
    assert "PB2_LOCAL_UI_FALLBACK_MS" not in STARTUP
    assert "app_main_report_topology_inventory" not in main
    assert position(main, "app_startup_wait_for_remote_ui();") < position(
        main, "app_shutdown_wait_and_run();")
    assert position(run, 'app_startup_log_elapsed("local_services_ready"') < position(
        run, 'ui_boot_set_stage("POCKETBEAGLE STORAGE...");')
    assert position(run, 'ui_boot_set_stage("POCKETBEAGLE STORAGE...");') < position(
        run, "xTaskCreatePinnedToCoreWithCaps(app_startup_remote_storage_task")
    assert position(worker, "app_startup_restore_remote_storage(&recording)") < position(
        worker, "storage_manager_publish_remote(generation)")
    assert position(worker, "storage_manager_publish_remote(generation)") < position(
        worker, "app_startup_wake_remote_waiter(&s_remote_ui_waiter)")
    assert position(worker, "app_startup_wake_remote_waiter(&s_remote_ui_waiter)") < position(
        worker, "ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500))")
    assert position(wait, "app_startup_remote_ui_admitted(generation)") < position(
        wait, "ui_init()")
    assert position(wait, "ui_init()") < position(
        wait, "keypad_start_event_monitor(ui_handle_keypad_event, NULL)")
    assert position(wait, "keypad_start_event_monitor(ui_handle_keypad_event, NULL)") < position(
        wait, 'app_startup_log_elapsed("interactive_ready"')


def test_pb2_does_not_start_radio_in_local_services():
    services = function_section(STARTUP, "static void app_startup_initialize_services(", "void app_startup_run(void)")
    assert re.search(r"#if !CONFIG_PB2_REMOTE_STORAGE \|\| CONFIG_APP_PB2_BENCH_WITHOUT_BOARD\s+ESP_ERROR_CHECK\(\s*wifi_manager_start\(\)", services)
    wait = function_section(STARTUP, "void app_startup_wait_for_remote_ui(void)")
    assert wait.index('"interactive_ready"') < wait.index("web_server_boot_cache_ready()") < wait.index("wifi_manager_start()")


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
def pb2_app_main_startup(tmp_path_factory):
    """Drive the exact app_main, startup dispatcher and recovery worker on a host clock."""
    directory = tmp_path_factory.mktemp("pb2-app-main")
    (directory / "app_main_startup_test.c").write_bytes(
        (REPO_ROOT / "tests/host/app_main_startup_test.c").read_bytes()
    )
    main = (REPO_ROOT / "main/main.c").read_text(encoding="utf-8")
    storage = (REPO_ROOT / "components/storage_manager/storage_manager.c").read_text(encoding="utf-8")
    recorder = (REPO_ROOT / "components/seismic_recorder/seismic_recorder.c").read_text(encoding="utf-8")

    def production_function(source, signature):
        return function_section(source, signature, "\n}\n") + "\n}\n"

    remote_state = function_section(
        STARTUP, "static atomic_bool s_remote_storage_running;", "static void app_startup_initialize_core(void)"
    ).split("\n#endif\n\n\nvoid app_startup_stop_remote_storage")[0]
    entries = [
        production_function(storage, "void storage_manager_begin_remote_restore(void)"),
        production_function(storage, "void storage_manager_end_remote_restore(void)"),
        production_function(storage, "void storage_manager_publish_remote(uint32_t generation)"),
        "static " + production_function(storage, "esp_err_t storage_manager_operation_begin(void)"),
        "static " + production_function(storage, "void storage_manager_operation_end(void)"),
        "static " + production_function(recorder, "esp_err_t seismic_recorder_init(void)"),
        production_function((REPO_ROOT / "components/web_server/web_status_json_objects.c").read_text(encoding="utf-8"),
                            "bool web_server_boot_cache_ready(void)"),
        remote_state,
        function_section(STARTUP, "static void app_startup_start_interactive_ui(uint32_t startup_started_ms)\n{",
                         "\n}\n") + "\n}\n",
        "static void app_startup_initialize_services(uint32_t start, const app_startup_module_policy_t *policy)"
        "{ (void)start; (void)policy; ticks = 1800; }",
        function_section(STARTUP, "void app_startup_run(void)"),
        function_section(storage, "bool storage_manager_is_ready(void)", "esp_err_t storage_manager_operation_begin(void)")
            .replace("bool storage_manager_is_ready", "static bool storage_manager_is_ready"),
        function_section(main, "void app_main(void)"),
    ]
    (directory / "app_main_startup_extracted.inc").write_text(
        "#include <string.h>\n" + "\n".join(entries), encoding="utf-8"
    )
    compiler = compiler_from_args(None)
    assert compiler, "the existing host tests require a native C compiler"
    executable = directory / "startup.exe"
    msvc = is_msvc(compiler)
    flags = ["/nologo", "/std:c11", f"/Fe:{executable}"] if msvc else ["-std=c11", "-o", str(executable)]
    result = run_command(
        [*compiler, *flags, "app_main_startup_test.c"], cwd=directory,
        environment=load_msvc_environment(compiler) if msvc else None,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    return executable


@pytest.mark.parametrize("scenario", ["absent", "late", "lvgl-busy", "cache-retry", "cache-shutdown", "stale-generation"])
def test_pb2_app_main_local_ui_and_generation(pb2_app_main_startup, scenario):
    result = run_command([str(pb2_app_main_startup), scenario])
    print(result.stdout, end="")
    assert result.returncode == 0, result.stdout + result.stderr
    if scenario == "absent":
        assert "interactive=0 displays=0 keypads=0 stage=POCKETBEAGLE STORAGE..." in result.stdout
    elif scenario == "lvgl-busy":
        assert "local_services_ready=1800 interactive_ready=1902 delta=102" in result.stdout
    elif scenario == "late":
        assert "local_services_ready=1800 interactive_ready=2500 delta=700" in result.stdout
        assert "premature_write_admission=0 storage_ready=1" in result.stdout
