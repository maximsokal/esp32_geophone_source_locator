"""Static lifecycle contracts for MAX-55 shutdown ingress/drain ordering."""

from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]


def _read(relative: str) -> str:
    return (REPO_ROOT / relative).read_text(encoding="utf-8")


def _between(source: str, start: str, end: str) -> str:
    start_index = source.index(start)
    end_index = source.index(end, start_index)
    return source[start_index:end_index]


def test_keypad_gate_is_readable_and_closed_before_shutdown_latch():
    header = _read("components/app_events/include/app_events.h")
    events = _read("components/app_events/app_events.c")
    power = _read("components/power_control/power_button_adapter.c")

    assert "bool app_events_keypad_delivery_enabled(void);" in header
    getter = _between(
        events,
        "bool app_events_keypad_delivery_enabled(void)",
        "static esp_err_t app_events_post_internal",
    )
    assert "memory_order_acquire" in getter

    long_press = _between(
        power,
        "event != BUTTON_LONG_PRESS_START",
        "const uint32_t latch_ms",
    )
    assert long_press.index("app_events_set_keypad_delivery_enabled(false)") < long_press.index(
        "POWER_EVENT_SHUTDOWN_REQUESTED"
    )


def test_ui_drops_pending_keypad_after_gate_close_but_keeps_other_events():
    source = _read("components/ui/ui_event_dispatcher.c")
    keypad = _between(
        source,
        "if (event.event_id == APP_EVENT_KEYPAD)",
        "else {\n            ui_dispatch_app_event_locked",
    )
    assert "!app_events_keypad_delivery_enabled()" in keypad
    assert keypad.index("!app_events_keypad_delivery_enabled()") < keypad.index(
        "ui_dispatch_key_locked"
    )
    assert "ui_dispatch_app_event_locked(" in source


def test_web_component_depends_on_power_control_and_policy_fails_closed():
    cmake = _read("components/web_server/CMakeLists.txt")
    header = _read("components/web_server/web_server_lifecycle_policy.h")
    internal = _read("components/web_server/web_server_internal.h")

    requires = _between(cmake, "    REQUIRES\n", "    EMBED_FILES")
    assert "        power_control\n" in requires
    assert "return !shutdown_requested;" in header
    assert "web_lifecycle_small_body_timeout_retry_allowed" in header
    assert "return false;" in header
    assert "power_control_is_shutdown_requested" in internal
    assert "web_server_shutdown_requested" in internal


def test_control_admission_precedes_scan_and_body_is_bounded_and_shutdown_aware():
    source = _read("components/web_server/web_api_control.c")
    handler = source[source.index("static esp_err_t web_api_control_handler"):]
    assert handler.index("web_server_shutdown_requested()") < handler.index(
        "web_control_scan_try_handle"
    )

    reader = _between(
        source,
        "static esp_err_t web_control_read_body",
        "static esp_err_t web_control_send_result",
    )
    assert reader.count("web_server_shutdown_requested()") >= 2
    timeout = reader[reader.index("received == HTTPD_SOCK_ERR_TIMEOUT"):]
    assert "return ESP_ERR_TIMEOUT;" in timeout

    action_copy = handler.index("memcpy(action_copy")
    final_gate = handler.index("web_server_shutdown_requested()", action_copy)
    process = handler.index("web_control_process(", final_gate)
    assert final_gate < process


def test_scan_upload_keeps_bulk_timeout_policy_and_finishes_fully_accepted_work():
    source = _read("components/web_server/web_scan_store.c")
    assert "#define WEB_SCAN_RECV_TIMEOUTS    5U" in source

    save = _between(
        source,
        "static esp_err_t web_scan_save",
        "static esp_err_t web_scan_open_for_stream",
    )
    recv_index = save.index("httpd_req_recv(")
    assert save.rfind("web_server_shutdown_requested()", 0, recv_index) >= 0
    post_recv_gate = save.index("web_server_shutdown_requested()", recv_index)
    write_index = save.index("web_scan_write_chunk", recv_index)
    assert post_recv_gate < write_index

    close_index = save.index("web_scan_close_writer")
    commit_index = save.index("web_scan_commit_scan_temp", close_index)
    assert "web_server_shutdown_requested()" not in save[close_index:commit_index]
    assert "shutdown admission boundary" in save[close_index:commit_index]
    assert "web_scan_remove_temp_best_effort(temp_path)" in save


def test_wifi_setup_rechecks_latch_before_credentials_and_radio_transition():
    source = _read("components/web_server/web_wifi_setup.c")
    handler = _between(
        source,
        "static esp_err_t web_wifi_setup_post_handler",
        "esp_err_t web_wifi_setup_register",
    )
    assert handler.index("web_server_shutdown_requested()") < handler.index(
        "web_wifi_setup_request_read_body"
    )

    parse_index = handler.index("web_wifi_setup_form_parse")
    save_index = handler.index("wifi_manager_save_sta_credentials")
    assert handler.index("web_server_shutdown_requested()", parse_index) < save_index

    delay_index = handler.index("vTaskDelay(")
    connect_index = handler.index("wifi_manager_connect_saved")
    assert handler.rfind("web_server_shutdown_requested()", 0, delay_index) >= 0
    assert handler.index("web_server_shutdown_requested()", delay_index) < connect_index
    assert '.uri = "/api/wifi/setup"' in source


def test_other_small_body_readers_remain_fail_on_timeout_or_error():
    wifi_reader = _read("components/web_server/web_wifi_setup_request.c")
    client_log = _read("components/web_server/web_client_log.c")
    onboarding = _read("components/web_server/web_https_onboarding.c")

    assert "if (result <= 0)" in wifi_reader
    assert "continue;" not in wifi_reader
    assert "received == HTTPD_SOCK_ERR_TIMEOUT" in client_log
    assert "? ESP_ERR_TIMEOUT" in client_log

    report_start = onboarding.index("static esp_err_t web_onboarding_read_report")
    report_tail = onboarding[report_start:]
    assert "if (result <= 0)" in report_tail
    assert "continue;" not in _between(
        report_tail,
        "static esp_err_t web_onboarding_read_report",
        "static bool web_onboarding_json_true",
    )


def test_localization_import_checks_shutdown_at_admission_and_before_committing():
    handler = _between(
        _read("components/web_server/web_localization_api.c"),
        "static esp_err_t web_localization_import_handler(",
        "static bool web_localization_add_numbers(",
    )
    admission = handler.index("web_server_shutdown_requested()")
    parse = handler.index("cJSON_Parse(body)")
    commit = handler.index("web_server_try_begin_mutation()", parse)
    assert admission < handler.index("httpd_req_recv(") < parse < commit
    assert commit < handler.index("localization_run_store_write(") < handler.index("web_server_end_mutation()")
    assert handler.count('httpd_resp_send_custom_err(request, "409 Conflict"') == 2


def test_web_mutation_gate_drains_admitted_and_background_writers(tmp_path):
    from tools.run_host_tests import compiler_from_args, is_msvc, load_msvc_environment, run_command

    gate = _between(
        _read("components/web_server/web_server_prepare.c"),
        "static atomic_bool s_mutation_gate_closed;",
        "void web_server_defer_status_cache_refresh(void)",
    )
    source = tmp_path / "mutation_gate.c"
    executable = tmp_path / "mutation_gate.exe"
    source.write_text(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
static bool shutdown_latched, localization_active, localization_admission_closed;
static bool web_server_shutdown_requested(void) { return shutdown_latched; }
static bool localization_job_is_busy(void) { return localization_active; }
static void localization_job_close_admission(void) { localization_admission_closed = true; }
void web_server_end_mutation(void);
''' + gate + r'''
int main(void)
{
    assert(!web_server_mutations_pending());
    assert(web_server_try_begin_mutation());
    shutdown_latched = true;
    assert(!web_server_try_begin_mutation());
    web_server_close_mutation_gate();
    assert(localization_admission_closed);
    assert(web_server_mutations_pending());
    shutdown_latched = false;
    assert(!web_server_try_begin_mutation());
    localization_active = true;
    web_server_end_mutation();
    assert(web_server_mutations_pending());
    localization_active = false;
    assert(!web_server_mutations_pending());
    return 0;
}
''', encoding="utf-8")
    compiler = compiler_from_args(None)
    assert compiler, "the test needs a native C compiler"
    msvc = is_msvc(compiler)
    flags = (["/nologo", "/std:c11", "/experimental:c11atomics", f"/Fe:{executable}"]
             if msvc else ["-std=c11", "-o", str(executable)])
    environment = load_msvc_environment(compiler) if msvc else None
    build = run_command([*compiler, *flags, str(source)], cwd=tmp_path, environment=environment)
    assert build.returncode == 0, build.stdout + build.stderr
    run = run_command([str(executable)])
    assert run.returncode == 0, run.stdout + run.stderr


def test_shutdown_drains_recovery_and_network_before_dependent_services():
    source = _read("main/app_shutdown.c")
    body = source[source.index("void app_shutdown_wait_and_run(void)"):]

    order = [
        "keypad_stop_event_monitor();",
        "seismic_acquisition_prepare_shutdown();",
        "object_recovery_stop_background();",
        "app_shutdown_stop_network();",
        "measurement_service_shutdown();",
        "nrf_topology_service_stop();",
        "sensor_bus_deinit();",
        "seismic_recorder_stop();",
        "seismic_recorder_wait_for_stop();",
        "ui_shutdown();",
        "object_service_shutdown();",
        "seismic_acquisition_stop();",
        "app_shutdown_stop_storage();",
    ]
    positions = [body.index(token) for token in order]
    assert positions == sorted(positions)
    assert body.count("app_shutdown_stop_network();") == 1


def test_measurement_shutdown_failure_retains_task_dependencies_but_still_cuts_power():
    # Critical battery: a measurement worker that did not stop in time must not keep the device
    # powered. Its dependencies are still left alone (nothing is torn down below its feet); the
    # queued writes were already drained before the network went away.
    source = _read("main/app_shutdown.c")
    body = source[source.index("void app_shutdown_wait_and_run(void)"):]
    assert "const esp_err_t measurement_err = measurement_service_shutdown();" in body
    assert "runtime_observability_beat(RUNTIME_TASK_CONTROL, 0U);" in body
    assert "if (!plan.full_teardown)" in body
    failure = body.split("if (!plan.full_teardown)", 1)[1].split(
        "runtime_observability_set_health_phase(", 1
    )[0]

    assert "skipping full teardown and entering power-off policy" in failure
    assert 'runtime_observability_log_snapshot("measurement-shutdown-failed");' in failure
    assert "deferring poweroff" not in failure
    assert "return;" not in failure
    assert "app_shutdown_execute_power_off(shutdown_reason);" in failure
    assert "sensor_bus_deinit();" not in failure
    assert "seismic_recorder_stop();" not in failure
    assert "app_shutdown_stop_storage();" not in failure

    import subprocess
    import sys
    from pathlib import Path

    repo_root = Path(__file__).resolve().parents[2]
    result = subprocess.run(
        [
            sys.executable,
            "tools/run_host_tests.py",
            "--manifest",
            "tests/host/manifest.d/shutdown-drain-policy.json",
            "--only",
            "app_shutdown_policy_bridge_off",
            "--only",
            "app_shutdown_policy_bridge_on",
        ],
        cwd=repo_root,
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 0, result.stdout + result.stderr


def test_insights_shutdown_precedes_web_and_wifi_teardown():
    source = _read("main/app_shutdown.c")
    helper = _between(
        source,
        "static void app_shutdown_stop_network(void)",
        "static void app_shutdown_stop_storage(void)",
    )
    assert helper.index("insights_bridge_shutdown();") < helper.index("web_server_stop();")
    assert helper.index("web_server_stop();") < helper.index("wifi_manager_stop();")


def test_web_stopped_plan_keeps_https_http_exit_order():
    source = _read("components/web_server/web_server_lifecycle_policy.c")
    stopped = _between(
        source,
        "static const web_lifecycle_action_t stopped[]",
        "const web_lifecycle_action_t *plan",
    )
    assert stopped.index("WEB_LIFECYCLE_ACTION_HTTPS_STOP") < stopped.index(
        "WEB_LIFECYCLE_ACTION_HTTP_STOP"
    ) < stopped.index("WEB_LIFECYCLE_ACTION_EXIT")
