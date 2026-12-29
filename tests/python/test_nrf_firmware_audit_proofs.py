"""TDD & PDD proof suite for nRF54L15 firmware audit (analysis-only, zero production edits).

Extracts unchanged Zephyr production handler bodies with SHA-256 provenance and
compiles both native C11 tests and extracted-handler probes via tools/run_host_tests.py.
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import pytest

ROOT = Path(__file__).resolve().parents[2]
BUILD_ROOT = ROOT / ".test-build" / "nrf-audit-proofs"


def extract_function(source: str, name: str) -> tuple[str, int, str]:
    """Extract exact balanced-brace function body from C source."""
    pattern = re.compile(
        r"(?m)^(?:static\s+)?[\w* \t]+\b" + re.escape(name) + r"\s*\([^;{}]*\)\s*\{"
    )
    match = pattern.search(source)
    assert match is not None, f"Function {name!r} not found"
    start = match.start()
    brace = match.end() - 1
    depth = 1
    end = brace + 1
    while depth:
        ch = source[end]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
        end += 1
    body = source[start:end]
    line = source[:start].count("\n") + 1
    digest = hashlib.sha256(body.encode("utf-8")).hexdigest()
    return body, line, digest


def build_probe_binary(
    name: str,
    c_sources: list[str],
    include_dirs: list[str],
    libraries: list[str] | None = None,
    defines: list[str] | None = None,
) -> Path:
    """Compile a probe binary using tools/run_host_tests.py and return its .exe path."""
    out_dir = BUILD_ROOT / name
    out_dir.mkdir(parents=True, exist_ok=True)
    manifest = {
        "version": 1,
        "tests": [
            {
                "name": name,
                "sources": c_sources,
                "include_dirs": include_dirs,
                "libraries": libraries or [],
                "defines": defines or [],
            }
        ],
    }
    manifest_path = out_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    proc = subprocess.run(
        [
            sys.executable,
            "tools/run_host_tests.py",
            "--manifest",
            str(manifest_path),
            "--build-dir",
            str(out_dir / "build"),
        ],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )
    assert proc.returncode == 0, f"Build/ctrl failed for {name}:\n{proc.stdout}"
    exe = out_dir / "build" / name / f"{name}.exe"
    if not exe.is_file():
        exe = out_dir / "build" / name / name
    assert exe.is_file(), f"Built binary not found: {exe}"
    return exe


def run_case(exe: Path, case: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(exe), case],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )


def assert_case_passes(exe: Path, case: str) -> None:
    proc = run_case(exe, case)
    if proc.returncode != 0:
        code_hex = f"0x{proc.returncode & 0xFFFFFFFF:08X}"
        pytest.fail(
            f"Case {case} failed with exit code {proc.returncode} ({code_hex}):\n{proc.stdout}"
        )


# =============================================================================
# Core C11 Suite (BUG-1, BUG-4, BUG-7, BUG-9)
# =============================================================================
@pytest.fixture(scope="module")
def core_exe() -> Path:
    return build_probe_binary(
        "nrf_firmware_audit_core",
        [
            "nRF54L15/src/nrf_upstream_protocol.c",
            "nRF54L15/src/nrf_cs_scheduler.c",
            "nRF54L15/src/nrf_cs_cycle_protocol.c",
            "nRF54L15/src/nrf_cs_cycle_runtime.c",
            "nRF54L15/src/nrf_sensor_bus.c",
            "nRF54L15/src/nrf_bme280.c",
            "tests/host/nrf_firmware_audit_tdd_pdd_test.c",
        ],
        ["nRF54L15/include"],
    )


def test_ctrl_bug1_flags_and_describe(core_exe: Path) -> None:
    assert_case_passes(core_exe, "ctrl_flags_and_describe")


def test_tdd_bug1_flag_bit_collision(core_exe: Path) -> None:
    assert_case_passes(core_exe, "tdd_bug1_flag_bit_collision")


def test_ctrl_bug4_cycle_relay_normal(core_exe: Path) -> None:
    assert_case_passes(core_exe, "ctrl_cycle_relay_normal")


def test_tdd_bug4a_relay_tick_skips_window(core_exe: Path) -> None:
    assert_case_passes(core_exe, "tdd_bug4a_relay_tick_skips_window")


def test_tdd_bug4b_relay_grant_aborts_active_execution(core_exe: Path) -> None:
    assert_case_passes(core_exe, "tdd_bug4b_relay_grant_aborts_active_execution")


def test_tdd_bug4c_unfinished_slot_window_protected(core_exe: Path) -> None:
    assert_case_passes(core_exe, "tdd_bug4c_unfinished_slot_window_protected")


def test_tdd_bug4d_expired_window_closes_and_advances(core_exe: Path) -> None:
    assert_case_passes(core_exe, "tdd_bug4d_expired_window_closes_and_advances")


def test_tdd_bug4e_duplicate_release_does_not_credit_future_duty(core_exe: Path) -> None:
    assert_case_passes(core_exe, "tdd_bug4e_duplicate_release_does_not_credit_future_duty")


def test_pdd_bug4_relay_never_skips_unclosed_ready_window(core_exe: Path) -> None:
    assert_case_passes(core_exe, "pdd_bug4_relay_never_skips_unclosed_ready_window")


def test_ctrl_bug7_bme280_sync_read_env(core_exe: Path) -> None:
    assert_case_passes(core_exe, "ctrl_bme280_sync_read_env")


def test_tdd_bug7_bme280_async_read_env_null_delay(core_exe: Path) -> None:
    assert_case_passes(core_exe, "tdd_bug7_bme280_async_read_env_null_delay")


def test_ctrl_bug9_scheduler_normal_attempts(core_exe: Path) -> None:
    assert_case_passes(core_exe, "ctrl_scheduler_normal_attempts")


def test_tdd_bug9_scheduler_attempts_u8_wrap(core_exe: Path) -> None:
    assert_case_passes(core_exe, "tdd_bug9_scheduler_attempts_u8_wrap")


def test_pdd_bug9_scheduler_attempt_number_strictly_positive(core_exe: Path) -> None:
    assert_case_passes(core_exe, "pdd_bug9_scheduler_attempt_number_strictly_positive")


# =============================================================================
# Probe 1 (BUG-1): Extracted estimate_measurement() + nrf_cs_cycle_record_describe()
# =============================================================================
@pytest.fixture(scope="module")
def probe1_exe() -> Path:
    out_dir = BUILD_ROOT / "probe1_estimate"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    impl2_path = ROOT / "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_2.inc"
    impl2 = impl2_path.read_text(encoding="utf-8")
    body, line, digest = extract_function(impl2, "estimate_measurement")
    (out_dir / "estimate_measurement.inc").write_text(
        f'#line {line} "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_2.inc"\n{body}\n',
        encoding="utf-8",
    )
    (out_dir / "provenance.json").write_text(
        json.dumps([{"function": "estimate_measurement", "line": line, "sha256": digest}], indent=2),
        encoding="utf-8",
    )

    probe_c = r"""
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nrf_cs_cycle_protocol.h"
#include "nrf_cs_distance_method.h"
#include "nrf_cs_ifft_quality.h"
#include "nrf_cs_iq_gap_fill.h"
#include "nrf_cs_measurement_quality.h"
#include "nrf_cs_pair_runtime_zephyr.h"
#include "nrf_cs_rf_diagnostics.h"
#include "nrf_cs_tone_stats.h"

#define CS_DE_NUM_CHANNELS 75U
#define CONFIG_BT_CS_DE_NFFT_SIZE 512U
#define NRF_CS_TONE_OK_THRESHOLD 15U
#define CS_DE_TONE_QUALITY_OK 0
#define CS_DE_TONE_QUALITY_BAD 1
#define CS_DE_QUALITY_OK 0
#define BT_CONN_LE_CS_ROLE_INITIATOR 0
#define NRF_CS_RF_MALFORMED (1U << 4)
#define NRF_CS_RF_ANTENNA_MISMATCH (1U << 0)

typedef int cs_de_quality_t;
typedef struct {
    unsigned n_ap, role, rtt_count;
    int32_t rtt_accumulated_half_ns;
    struct { float i_local[75], q_local[75], i_remote[75], q_remote[75]; } iq_tones[1];
    int tone_quality[1];
    struct { float ifft, phase_slope, rtt, best; } distance_estimates[1];
} cs_de_report_t;

struct ras_ranging_header { uint16_t ranging_counter; uint16_t config_id; };
struct ras_subevent_header { uint8_t subevent_done_status, ranging_done_status, ranging_abort_reason, subevent_abort_reason, num_steps_reported; };
struct bt_le_cs_subevent_step { uint8_t mode; };
struct net_buf_simple { uint16_t len; uint8_t data[8]; };

static cs_de_report_t s_de_report;
static uint16_t s_iq_counts[CS_DE_NUM_CHANNELS];
static float s_iq_ifft_scratch[2U * CONFIG_BT_CS_DE_NFFT_SIZE];
static nrf_cs_rf_diagnostics_t s_rf_diagnostics;
static int s_rf_flags;
static bool s_realtime_ras;
static struct net_buf_simple s_peer_owned, s_local_steps;
static nrf_cs_step_t s_timeout_step;

static int atomic_get(const int *v) { return *v; }
static uint16_t good_tone_channel_count(void) { return 75U; }
static nrf_cs_tone_stats_t current_tone_stats(void) {
    nrf_cs_tone_stats_t t = {75U, 75U, 0U, 0U, 0U};
    return t;
}
static bool checked_ranging_header(struct ras_ranging_header *h, void *c) { (void)h; (void)c; return true; }
static bool checked_subevent(struct ras_subevent_header *h, void *c) { (void)h; (void)c; return true; }
static bool checked_step(struct bt_le_cs_subevent_step *l, struct bt_le_cs_subevent_step *p, void *c) { (void)l; (void)p; (void)c; return true; }

struct ras_progress { uint8_t remaining; bool header_ok, terminal, saw_step, failed; };
static float s_in_ifft = 3.0f, s_in_phase = 3.0f, s_in_rtt = 3.0f;
static bool s_in_skipped = false;

static void bt_ras_rreq_rd_subevent_data_parse(
    struct net_buf_simple *p, struct net_buf_simple *l, int role,
    bool (*rh)(struct ras_ranging_header *, void *),
    bool (*sh)(struct ras_subevent_header *, void *),
    bool (*st)(struct bt_le_cs_subevent_step *, struct bt_le_cs_subevent_step *, void *),
    void *ctx)
{
    (void)p; (void)l; (void)role; (void)rh; (void)sh; (void)st;
    struct ras_progress *pr = (struct ras_progress *)ctx;
    pr->header_ok = true; pr->terminal = true; pr->saw_step = true; pr->remaining = 0U;
    s_peer_owned.len = 0U; s_local_steps.len = 0U;
}

static cs_de_quality_t cs_de_calc(cs_de_report_t *r)
{
    r->distance_estimates[0].ifft = s_in_ifft;
    r->distance_estimates[0].phase_slope = s_in_phase;
    r->distance_estimates[0].rtt = s_in_rtt;
    r->distance_estimates[0].best = s_in_ifft;
    return CS_DE_QUALITY_OK;
}
static void cs_de_combined_iq_calculate(void *iq, float *out) { (void)iq; (void)out; }
static float cs_de_ifft(float *scratch)
{
    /* Populate a clean peak at bin 10 (or flat if skipped) */
    for (unsigned i = 0U; i < CONFIG_BT_CS_DE_NFFT_SIZE; ++i) scratch[i] = 1.0f;
    if (!s_in_skipped) {
        scratch[10] = 25.0f;
    }
    return s_in_ifft;
}
#include "nrf_cs_range_estimator.h"
static void nrf_cs_trace_zephyr_estimates(
    uint32_t a, float b, float c, float d, float e,
    uint8_t f, uint8_t g, uint8_t h, uint8_t i, uint8_t j,
    uint16_t k, float l, float m, uint8_t n, const char *o)
{
    (void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)g;(void)h;
    (void)i;(void)j;(void)k;(void)l;(void)m;(void)n;(void)o;
}

#include "estimate_measurement.inc"

static nrf_cs_measurement_t run_est(float ifft_m, float phase_m, float rtt_m, bool skipped)
{
    s_in_ifft = ifft_m; s_in_phase = phase_m; s_in_rtt = rtt_m; s_in_skipped = skipped;
    s_rf_diagnostics.flags = 0U; s_rf_flags = 0;
    s_peer_owned.len = 4U; s_local_steps.len = 4U;
    return estimate_measurement();
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "ctrl";
    if (strcmp(mode, "ctrl") == 0) {
        nrf_cs_measurement_t m = run_est(3.0f, 3.0f, 3.0f, false);
        assert(m.outcome == NRF_CS_OUTCOME_SUCCESS);
        assert(m.distance_mm == 1200);
        return 0;
    }
    if (strcmp(mode, "tdd_healthy") == 0) {
        nrf_cs_measurement_t m = run_est(3.0f, 3.0f, 3.0f, false);
        nrf_cs_cycle_record_t rec;
        char line[160];
        nrf_cs_cycle_record_from_measurement(0U, 1U, &m, &rec);
        assert(nrf_cs_cycle_record_describe(&rec, line, sizeof(line)) > 0);
        if (strstr(line, "cap=") != NULL) {
            fprintf(stderr, "BUG-1 PROVEN (healthy IFFT): %s\n", line);
            return 1;
        }
        return 0;
    }
    if (strcmp(mode, "tdd_disagree") == 0) {
        nrf_cs_measurement_t m = run_est(3.0f, 6.0f, 3.0f, false);
        nrf_cs_cycle_record_t rec;
        char line[160];
        nrf_cs_cycle_record_from_measurement(0U, 1U, &m, &rec);
        assert(nrf_cs_cycle_record_describe(&rec, line, sizeof(line)) > 0);
        if (strstr(line, "cap=methods_disagree") == NULL) {
            fprintf(stderr, "BUG-1 PROVEN (methods_disagree shadowed): %s\n", line);
            return 1;
        }
        return 0;
    }
    if (strcmp(mode, "pdd_describe") == 0) {
        uint64_t seed = UINT64_C(0x11112026);
        for (unsigned t = 0U; t < 200U; ++t) {
            seed = seed * UINT64_C(6364136223846793005) + 1U;
            const float ifft_m = 2.5f + (float)((seed >> 16) % 50U) * 0.1f;
            const float phase_m = 2.5f + (float)((seed >> 24) % 50U) * 0.1f;
            const float rtt_m = 2.5f + (float)((seed >> 32) % 50U) * 0.1f;
            nrf_cs_measurement_t m = run_est(ifft_m, phase_m, rtt_m, false);
            nrf_cs_cycle_record_t rec;
            char line[160];
            nrf_cs_cycle_record_from_measurement(0U, 1U, &m, &rec);
            assert(nrf_cs_cycle_record_describe(&rec, line, sizeof(line)) > 0);
            const bool has_peak_comp = (m.provider_quality_flags & NRF_CS_PROVIDER_PEAK_COMPENSATED) != 0U;
            const bool has_disagree = (m.provider_quality_flags & NRF_CS_PROVIDER_METHODS_DISAGREE) != 0U;
            if (has_peak_comp && strstr(line, "cap=peak_compensated") == NULL) {
                fprintf(stderr, "PDD_FAIL BUG-1: missing cap=peak_compensated in %s\n", line);
                return 1;
            }
            if (!has_peak_comp && has_disagree && strstr(line, "cap=methods_disagree") == NULL) {
                fprintf(stderr, "PDD_FAIL BUG-1: missing cap=methods_disagree in %s\n", line);
                return 1;
            }
            if (!has_peak_comp && !has_disagree && strstr(line, "cap=") != NULL) {
                fprintf(stderr, "PDD_FAIL BUG-1: unexpected cap= in %s\n", line);
                return 1;
            }
        }
        return 0;
    }
    return 2;
}
"""
    (out_dir / "probe1.c").write_text(probe_c, encoding="utf-8")
    return build_probe_binary(
        "probe1_estimate",
        [
            "nRF54L15/src/nrf_upstream_protocol.c",
            "nRF54L15/src/nrf_cs_cycle_protocol.c",
            "nRF54L15/src/nrf_cs_measurement_quality.c",
            (out_dir / "probe1.c").relative_to(ROOT).as_posix(),
        ],
        ["nRF54L15/include", out_dir.relative_to(ROOT).as_posix()],
        libraries=["m"],
    )


def test_ctrl_bug1_estimate_measurement_basic(probe1_exe: Path) -> None:
    assert_case_passes(probe1_exe, "ctrl")


def test_tdd_bug1_healthy_ifft_false_peak_compensated(probe1_exe: Path) -> None:
    assert_case_passes(probe1_exe, "tdd_healthy")


def test_tdd_bug1_methods_disagree_shadowed(probe1_exe: Path) -> None:
    assert_case_passes(probe1_exe, "tdd_disagree")


def test_pdd_bug1_provider_flags_and_describe_contract(probe1_exe: Path) -> None:
    assert_case_passes(probe1_exe, "pdd_describe")


# =============================================================================
# Probe 2 (BUG-2, BUG-3, BUG-6): Extracted connection & event handlers
# =============================================================================
@pytest.fixture(scope="module")
def probe2_exe() -> Path:
    out_dir = BUILD_ROOT / "probe2_connections"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    impl1 = (ROOT / "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_1.inc").read_text(encoding="utf-8")
    impl2 = (ROOT / "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_2.inc").read_text(encoding="utf-8")
    impl3 = (ROOT / "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_3.inc").read_text(encoding="utf-8")
    conns = (ROOT / "nRF54L15/src/nrf_cs_pair_runtime_zephyr_connections.inc").read_text(encoding="utf-8")

    types = impl1[impl1.index("typedef enum {"):impl1.index("K_MSGQ_DEFINE(")]
    (out_dir / "types.inc").write_text(types, encoding="utf-8")

    extracts = [
        (impl1, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_1.inc",
         ["runtime_post_event", "runtime_take_overflow_error", "runtime_active_step",
          "runtime_active_step_for_conn", "runtime_step_matches_active",
          "runtime_active_procedure_for_conn", "runtime_take_cancel",
          "runtime_start_advertising", "adv_retry_handler", "runtime_stop_advertising", "runtime_stop_scan",
          "runtime_reset_procedure", "runtime_reset_ranging", "op_connect"]),
        (impl2, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_2.inc",
         ["op_cleanup", "runtime_adapter_complete", "timeout_work_handler",
          "cleanup_work_handler", "maybe_complete_measurement", "maybe_request_on_demand_data"]),
        (impl3, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_3.inc",
         ["event_work_handler", "execute_work_handler",
          "nrf_cs_pair_runtime_zephyr_execute",
          "nrf_cs_pair_runtime_zephyr_set_radio_enabled",
          "nrf_cs_pair_runtime_zephyr_is_busy"]),
        (conns, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_connections.inc",
         ["connected_cb", "disconnected_cb"]),
    ]
    prov = []
    inc_lines = []
    for src_text, rel_path, fn_names in extracts:
        for fn in fn_names:
            body, line, digest = extract_function(src_text, fn)
            fname = f"{fn}.inc"
            (out_dir / fname).write_text(f'#line {line} "{rel_path}"\n{body}\n', encoding="utf-8")
            inc_lines.append(f'#include "{fname}"')
            prov.append({"function": fn, "path": rel_path, "line": line, "sha256": digest})
    (out_dir / "all_handlers.inc").write_text("\n".join(inc_lines) + "\n", encoding="utf-8")
    (out_dir / "provenance.json").write_text(json.dumps(prov, indent=2), encoding="utf-8")

    probe_c = r"""
#ifdef _MSC_VER
#pragma warning(disable:4152)
#endif
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nrf_cs_cycle_runtime.h"
#include "nrf_cs_event_overflow.h"
#include "nrf_cs_pair_adapter.h"
#include "nrf_cs_pair_runtime_zephyr.h"
#include "nrf_cs_pair_runtime_zephyr_bridge.h"
#include "nrf_cs_rf_diagnostics.h"
#include "nrf_log_events.h"

#define ARG_UNUSED(x) (void)(x)
#define LOG_ERR(...) ((void)0)
#define LOG_WRN(...) ((void)0)
#define K_NO_WAIT 0
#define K_MSEC(x) (x)
#define RAS_FEAT_REALTIME_RD 1U
#define NRF_WATCHDOG_PARTICIPANT_BT_CS_PROGRESS 2
#define NRF_CS_EVENT_QUEUE_DEPTH 24U
#define NRF_CS_RANGING_COUNTER_NONE 0xFFFFU
#define BT_HCI_ERR_REMOTE_USER_TERM_CONN 0x13
#define NRF_CS_REFLECTOR_ADV_PARAM NULL
#define NRF_CS_INITIATOR_SCAN_PARAM NULL

struct bt_conn { unsigned refs; };
struct k_work { int unused; };
struct k_work_delayable { struct k_work work; };
struct k_spinlock { int unused; };
typedef unsigned k_spinlock_key_t;
typedef int atomic_val_t;
struct net_buf_simple { uint16_t len; uint8_t data[16]; };
struct bt_conn_le_cs_config { uint8_t id; };

#include "types.inc"

static struct k_spinlock s_event_queue_overflow_lock, s_cancel_lock;
static runtime_event_t s_overflow_error;
static bool s_overflow_error_pending;
static uint32_t s_event_queue_overflow_total;
static struct k_work s_event_work, s_cleanup_work, s_execute_work;
static struct k_work_delayable s_timeout_work, s_adv_retry_work;
static int s_adv_retry_pending, s_execute_pending, s_radio_session, s_adv_retry_session, s_event_wakeup_pending;
static bool s_radio_disable_overflow_pending;
static nrf_cs_pair_adapter_t s_adapter;
static bool s_started = true, s_advertising, s_scanning;
static int s_radio_enabled = 1;
static nrf_cs_node_id_t s_node_id = 0U, s_scan_target = 0xFFU;
static struct bt_conn *s_outgoing_conn, *s_incoming_conn;
static bool s_outgoing_connected;
static int s_disconnect_retry_pending, s_disconnect_retry_request;
static int s_incoming_disconnect_pending, s_incoming_activity_ms, s_incoming_activity_seen;
static nrf_cs_step_t s_timeout_step, s_cancel_step;
static bool s_cancel_pending;
static int64_t s_attempt_deadline_ms;
static nrf_cs_rf_diagnostics_t s_rf_diagnostics;
static int s_rf_tx_power = NRF_CS_RF_UNAVAILABLE, s_rf_status, s_rf_flags;
static int s_measurement_state, s_procedure_accepted, s_reflector_procedure_active;
static nrf_cs_pair_runtime_complete_cb_t s_user_complete_cb;
static void *s_user_complete_context;
static uint8_t s_service_data[3] = {0, 0, 0};
static const struct bt_data { int unused; } s_ad[1] = {{0}};
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
static struct net_buf_simple s_local_steps, s_peer_rx, s_peer_owned;
static uint16_t s_local_counter = NRF_CS_RANGING_COUNTER_NONE;
static uint16_t s_peer_counter = NRF_CS_RANGING_COUNTER_NONE;
static uint16_t s_ready_counter = NRF_CS_RANGING_COUNTER_NONE;
static bool s_local_complete, s_peer_complete, s_realtime_ras, s_on_demand_request_started;
static int s_local_data_frozen, s_peer_data_frozen;
static int s_expected_counter = NRF_CS_RANGING_COUNTER_NONE;
static struct bt_conn_le_cs_config s_cs_config;
static nrf_cs_pair_runtime_final_hint_cb_t s_relay_final_hint_cb;
static nrf_cs_pair_runtime_released_cb_t s_relay_released_cb;
static int s_event_queue;

/* Harness observables */
static uint64_t s_now = 1000U;
static bool s_controller_advertising;
static unsigned s_disconnect_calls, s_scan_starts, s_callbacks, s_event_submits, s_adv_retries;
static int s_disconnect_result, s_reschedule_result = 1, s_submit_result = 1;
static nrf_cs_outcome_t s_last_outcome;
static runtime_event_t s_fifo[NRF_CS_EVENT_QUEUE_DEPTH];
static unsigned s_fifo_head, s_fifo_tail, s_fifo_count;

static k_spinlock_key_t k_spin_lock(struct k_spinlock *l) { (void)l; return 0U; }
static void k_spin_unlock(struct k_spinlock *l, k_spinlock_key_t k) { (void)l; (void)k; }
static void atomic_set(int *v, int n) { *v = n; }
static int atomic_get(const int *v) { return *v; }
static bool atomic_cas(int *v, int o, int n) { if (*v == o) { *v = n; return true; } return false; }
static int64_t k_uptime_get(void) { return (int64_t)s_now; }
static uint32_t k_uptime_get_32(void) { return (uint32_t)s_now; }
static struct bt_conn *bt_conn_ref(struct bt_conn *c) { ++c->refs; return c; }
static void bt_conn_unref(struct bt_conn *c) { assert(c->refs > 0U); --c->refs; }
static int bt_conn_disconnect(struct bt_conn *c, uint8_t r) { (void)c; (void)r; ++s_disconnect_calls; return s_disconnect_result; }
static int bt_le_adv_start(const void *p, const void *a, size_t n, const void *s, size_t sn)
{ (void)p;(void)a;(void)n;(void)s;(void)sn; s_controller_advertising = true; return 0; }
static int bt_le_adv_stop(void) { s_controller_advertising = false; return 0; }
static int bt_le_scan_start(const void *p, void *cb) { (void)p; (void)cb; ++s_scan_starts; return 0; }
static int bt_le_scan_stop(void) { return 0; }
static void scan_device_found(void) {}
static int submit_cs_work(struct k_work *w) { (void)w; ++s_event_submits; return s_submit_result; }
static int reschedule_cs_work(struct k_work_delayable *w, int ms) { (void)w; (void)ms; if (s_reschedule_result < 0) return s_reschedule_result; ++s_adv_retries; return 1; }
static int k_work_cancel_delayable(struct k_work_delayable *w) { (void)w; return 0; }
static int k_msgq_put(int *q, const runtime_event_t *e, int w)
{
    (void)q; (void)w;
    if (s_fifo_count >= NRF_CS_EVENT_QUEUE_DEPTH) return -ENOMSG;
    s_fifo[s_fifo_tail] = *e;
    s_fifo_tail = (s_fifo_tail + 1U) % NRF_CS_EVENT_QUEUE_DEPTH;
    ++s_fifo_count;
    return 0;
}
static int k_msgq_get(int *q, runtime_event_t *e, int w)
{
    (void)q; (void)w;
    if (s_fifo_count == 0U) return -ENOMSG;
    *e = s_fifo[s_fifo_head];
    s_fifo_head = (s_fifo_head + 1U) % NRF_CS_EVENT_QUEUE_DEPTH;
    --s_fifo_count;
    return 0;
}
static void net_buf_simple_reset(struct net_buf_simple *b) { b->len = 0U; }
static void nrf_log_runtime_zephyr_append_event(uint16_t e, uint32_t a, uint32_t b) { (void)e;(void)a;(void)b; }
static void nrf_cs_trace_zephyr_event(const char *l, uint32_t a, int s, uint8_t p) { (void)l;(void)a;(void)s;(void)p; }
static void nrf_cs_trace_zephyr_execute(uint32_t a, uint8_t b, uint8_t c, uint8_t d, uint8_t e, uint32_t f) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f; }
static void nrf_cs_trace_zephyr_timeout(uint32_t a, uint8_t b, uint32_t c) { (void)a;(void)b;(void)c; }
static void nrf_cs_trace_zephyr_result(uint32_t a, uint8_t b, int32_t c, uint16_t d, uint8_t e, const nrf_cs_pair_adapter_timing_t *t) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)t; }
static void nrf_watchdog_zephyr_checkin(int p) { (void)p; }
static void runtime_emit_rf_diagnostics(const nrf_cs_step_t *s) { (void)s; }
static void configure_reflector_connection(struct bt_conn *c) { (void)c; }
static void configure_reflector_procedure(struct bt_conn *c, uint8_t id) { (void)c; (void)id; }
static int noop_op(void *c) { (void)c; return 0; }
static int cfg_op(void *c, bool rt) { (void)c; (void)rt; return 0; }
static uint32_t now_op(void *c) { (void)c; return (uint32_t)s_now; }
static int op_connect(void *c, nrf_cs_node_id_t r);
static int op_cleanup(void *c);
static void cleanup_work_handler(struct k_work *w);
static const nrf_cs_pair_adapter_ops_t s_adapter_ops = {
    .connect = op_connect, .secure = noop_op, .exchange_mtu = noop_op,
    .discover_ras = noop_op, .read_features = noop_op, .configure_ranging_data = cfg_op,
    .exchange_capabilities = noop_op, .create_config = noop_op,
    .enable_cs_security = noop_op, .start_procedure = noop_op,
    .cleanup = op_cleanup, .now_ms = now_op, .context = NULL,
};
static nrf_cs_measurement_t estimate_measurement(void) { nrf_cs_measurement_t m = {0}; return m; }
static int bt_ras_rreq_cp_get_ranging_data(struct bt_conn *c, struct net_buf_simple *b, uint16_t cnt, void *cb)
{ (void)c;(void)b;(void)cnt;(void)cb; return 0; }
static void ranging_data_received_cb(struct bt_conn *c, uint16_t cnt, int err) { (void)c;(void)cnt;(void)err; }

static int runtime_stop_advertising(void);
static void adv_retry_handler(struct k_work *w);
#include "all_handlers.inc"

static void complete_cb(const nrf_cs_step_t *s, const nrf_cs_measurement_t *m, void *c)
{ (void)s; (void)c; ++s_callbacks; s_last_outcome = m->outcome; }

static void reset_env(void)
{
    s_fifo_head = s_fifo_tail = s_fifo_count = 0U;
    s_overflow_error_pending = false;
    s_outgoing_conn = NULL; s_incoming_conn = NULL;
    s_outgoing_connected = false;
    s_advertising = false; s_controller_advertising = false;
    s_scanning = false; s_radio_enabled = 1;
    s_execute_pending = 0; s_incoming_disconnect_pending = 0;
    s_disconnect_calls = 0U; s_scan_starts = 0U; s_callbacks = 0U;
    s_event_submits = 0U; s_adv_retries = 0U;
    s_disconnect_result = 0; s_reschedule_result = 1; s_submit_result = 1;
    s_disconnect_retry_pending = 0; s_radio_disable_overflow_pending = false;
    assert(nrf_cs_pair_adapter_init(&s_adapter, &s_adapter_ops) == NRF_CS_PAIR_ADAPTER_OK);
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "ctrl";
    reset_env();

    if (strcmp(mode, "ctrl") == 0) {
        struct bt_conn inc = {.refs = 1U};
        assert(runtime_start_advertising() == 0);
        assert(s_advertising && s_controller_advertising);
        s_controller_advertising = false;
        connected_cb(&inc, 0U);
        assert(s_incoming_conn == &inc && inc.refs == 3U);
        disconnected_cb(&inc, 0x13U);
        event_work_handler(NULL);
        assert(s_incoming_conn == NULL && inc.refs == 1U && s_controller_advertising);
        return 0;
    }

    if (strcmp(mode, "tdd_bug2_err") == 0) {
        struct bt_conn conn = {.refs = 1U};
        s_outgoing_conn = &conn;
        /* Adapter is IDLE (!runtime_active_step) */
        connected_cb(&conn, 0x3eU);
        if (s_outgoing_conn != NULL || conn.refs != 0U) {
            fprintf(stderr, "BUG-2 PROVEN (err): s_outgoing_conn=%p refs=%u\n",
                    (void *)s_outgoing_conn, conn.refs);
            return 1;
        }
        return 0;
    }

    if (strcmp(mode, "tdd_bug2_live") == 0) {
        struct bt_conn conn = {.refs = 1U};
        s_outgoing_conn = &conn;
        connected_cb(&conn, 0U);
        /* Zephyr async contract: live connection stays in s_outgoing_conn until disconnected_cb. */
        if (s_disconnect_calls != 1U || s_outgoing_conn != &conn || conn.refs != 1U ||
            !nrf_cs_pair_runtime_zephyr_is_busy()) {
            fprintf(stderr, "BUG-2 (live) failed: disc=%u outgoing=%p refs=%u busy=%d\n",
                    s_disconnect_calls, (void *)s_outgoing_conn, conn.refs,
                    (int)nrf_cs_pair_runtime_zephyr_is_busy());
            return 1;
        }
        disconnected_cb(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        if (s_outgoing_conn != NULL || conn.refs != 0U || !s_controller_advertising) {
            fprintf(stderr, "BUG-2 (live disconnect) failed: outgoing=%p refs=%u adv=%d\n",
                    (void *)s_outgoing_conn, conn.refs, (int)s_controller_advertising);
            return 1;
        }
        return 0;
    }

    if (strcmp(mode, "tdd_bug3a") == 0) {
        struct bt_conn inc = {.refs = 1U};
        nrf_cs_step_t step = {.cycle_id = 1U, .attempt_id = 1U, .initiator = 0U, .reflector = 1U, .timeout_ms = 500U};
        assert(nrf_cs_pair_runtime_zephyr_execute(&step, complete_cb, NULL) == 0);
        assert(s_execute_pending == 1);
        connected_cb(&inc, 0U);
        execute_work_handler(NULL);
        cleanup_work_handler(NULL);
        if (s_incoming_conn != NULL || s_scan_starts != 1U || s_callbacks != 0U) {
            fprintf(stderr, "BUG-3a PROVEN: s_incoming_conn=%p scan_starts=%u callbacks=%u\n",
                    (void *)s_incoming_conn, s_scan_starts, s_callbacks);
            return 1;
        }
        return 0;
    }

    if (strcmp(mode, "tdd_bug3b") == 0) {
        struct bt_conn inc = {.refs = 1U};
        assert(runtime_start_advertising() == 0);
        assert(s_advertising && s_controller_advertising);
        s_incoming_disconnect_pending = 1;
        s_controller_advertising = false; /* peripheral connect stops controller adv */
        connected_cb(&inc, 0U);
        s_incoming_disconnect_pending = 0;
        /* Late disconnected_cb for rejected incoming must not unref inc, but must restart adv. */
        disconnected_cb(&inc, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        if (inc.refs != 1U || !s_controller_advertising) {
            fprintf(stderr, "BUG-3b PROVEN: refs=%u controller_advertising=%d\n",
                    inc.refs, (int)s_controller_advertising);
            return 1;
        }
        return 0;
    }

    if (strcmp(mode, "tdd_bug6") == 0) {
        struct bt_conn inc = {.refs = 1U};
        connected_cb(&inc, 0U);
        assert(s_incoming_conn == &inc);
        /* Drain INCOMING_CONNECTED so the reflector link is established. */
        event_work_handler(NULL);
        assert(s_incoming_conn == &inc && s_disconnect_calls == 0U);
        /* Fill all 24 slots of the event queue with unrelated events. */
        runtime_event_t dummy = {.type = RUNTIME_EVENT_INCOMING_DISCONNECTED};
        while (k_msgq_put(&s_event_queue, &dummy, K_NO_WAIT) == 0) {}
        assert(nrf_cs_pair_runtime_zephyr_set_radio_enabled(false) == 0);
        event_work_handler(NULL);
        if (s_disconnect_calls == 0U) {
            fprintf(stderr, "BUG-6 PROVEN: radio disabled with full queue, disconnect_calls=%u\n",
                    s_disconnect_calls);
            return 1;
        }
        return 0;
    }

    if (strcmp(mode, "tdd_bug2_late_retry_fallback") == 0) {
        struct bt_conn conn = {.refs = 1U};
        s_outgoing_conn = &conn;
        s_disconnect_result = -ENOMEM;
        s_reschedule_result = -EBUSY;
        connected_cb(&conn, 0U);
        assert(s_disconnect_calls == 1U && s_disconnect_retry_pending == 1 && s_event_submits == 1U);
        s_disconnect_result = 0;
        event_work_handler(NULL);
        assert(s_disconnect_calls == 2U && s_disconnect_retry_pending == 0);
        disconnected_cb(&conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        assert(s_outgoing_conn == NULL && conn.refs == 0U && s_controller_advertising);
        return 0;
    }

    if (strcmp(mode, "tdd_bug3c_rejected_incoming_disconnect_failure") == 0) {
        struct bt_conn inc = {.refs = 1U};
        s_execute_pending = 1;
        s_disconnect_result = -ENOMEM;
        connected_cb(&inc, 0U);
        assert(s_incoming_conn == &inc && inc.refs == 2U && s_disconnect_retry_pending == 1 && s_adv_retries == 1U);
        s_disconnect_result = 0;
        adv_retry_handler(NULL);
        assert(s_disconnect_calls == 2U && s_disconnect_retry_pending == 0);
        disconnected_cb(&inc, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        assert(s_incoming_conn == NULL && inc.refs == 1U);
        return 0;
    }

    if (strcmp(mode, "tdd_bug6_overflow_submit_failure_and_retry") == 0) {
        struct bt_conn inc = {.refs = 1U};
        connected_cb(&inc, 0U);
        event_work_handler(NULL);
        assert(s_incoming_conn == &inc && s_disconnect_calls == 0U);
        runtime_event_t dummy = {.type = RUNTIME_EVENT_INCOMING_DISCONNECTED};
        while (k_msgq_put(&s_event_queue, &dummy, K_NO_WAIT) == 0) {}
        s_submit_result = -EBUSY;
        assert(nrf_cs_pair_runtime_zephyr_set_radio_enabled(false) == 0);
        assert(s_radio_disable_overflow_pending && s_adv_retries == 1U);
        s_submit_result = 1;
        const unsigned before_retry = s_event_submits;
        adv_retry_handler(NULL);
        assert(s_event_submits == before_retry + 1U);
        event_work_handler(NULL);
        assert(s_disconnect_calls == 1U);
        return 0;
    }

    if (strcmp(mode, "pdd_conn") == 0) {
        uint64_t seed = UINT64_C(0x23602026);
        struct bt_conn inc = {.refs = 1U};
        for (unsigned t = 0U; t < 100U; ++t) {
            reset_env();
            seed = seed * UINT64_C(6364136223846793005) + 1U;
            if ((seed & 1U) == 0U) {
                connected_cb(&inc, 0U);
                runtime_event_t dummy = {.type = RUNTIME_EVENT_INCOMING_DISCONNECTED};
                for (unsigned k = 0U; k < 24U; ++k) (void)k_msgq_put(&s_event_queue, &dummy, K_NO_WAIT);
                (void)nrf_cs_pair_runtime_zephyr_set_radio_enabled(false);
                event_work_handler(NULL);
                if (s_incoming_conn != NULL && s_disconnect_calls == 0U) {
                    fprintf(stderr, "PDD_FAIL BUG-6: seed=0x%llx trial=%u incoming not disconnected\n",
                            (unsigned long long)seed, t);
                    return 1;
                }
            }
        }
        return 0;
    }
    return 2;
}
"""
    (out_dir / "probe2.c").write_text(probe_c, encoding="utf-8")
    return build_probe_binary(
        "probe2_connections",
        [
            "nRF54L15/src/nrf_cs_pair_adapter.c",
            "nRF54L15/src/nrf_cs_event_overflow.c",
            (out_dir / "probe2.c").relative_to(ROOT).as_posix(),
        ],
        ["nRF54L15/include", out_dir.relative_to(ROOT).as_posix()],
    )


def test_ctrl_bug2_bug3_bug6_normal_connect_disconnect(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "ctrl")


def test_tdd_bug2_connected_cb_orphaned_outgoing_error_leaks(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "tdd_bug2_err")


def test_tdd_bug2_connected_cb_orphaned_outgoing_live_never_disconnected(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "tdd_bug2_live")


def test_tdd_bug3a_incoming_races_execute_pending(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "tdd_bug3a")


def test_tdd_bug3b_rejected_incoming_leaves_stale_advertising_flag(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "tdd_bug3b")


def test_tdd_bug6_radio_disable_dropped_on_full_event_queue(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "tdd_bug6")


def test_tdd_bug2_late_retry_fallback(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "tdd_bug2_late_retry_fallback")


def test_tdd_bug3c_rejected_incoming_disconnect_failure(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "tdd_bug3c_rejected_incoming_disconnect_failure")


def test_tdd_bug6_overflow_submit_failure_and_retry(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "tdd_bug6_overflow_submit_failure_and_retry")


def test_pdd_bug2_bug3_bug6_connection_lifecycle_invariants(probe2_exe: Path) -> None:
    assert_case_passes(probe2_exe, "pdd_conn")


# =============================================================================
# Probe 3 (BUG-5): Radio stays enabled after adv_start -ENOMEM + cycle release
# =============================================================================
@pytest.fixture(scope="module")
def probe3_exe() -> Path:
    out_dir = BUILD_ROOT / "probe3_radio"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    boot = (ROOT / "nRF54L15/src/nrf_bootstrap_runtime_zephyr.c").read_text(encoding="utf-8")
    impl1 = (ROOT / "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_1.inc").read_text(encoding="utf-8")
    impl3 = (ROOT / "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_3.inc").read_text(encoding="utf-8")

    for src, rel, fn in [
        (boot, "nRF54L15/src/nrf_bootstrap_runtime_zephyr.c", "nrf_bootstrap_runtime_zephyr_cs_cycle_tick"),
        (impl1, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_1.inc", "runtime_start_advertising"),
        (impl1, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_1.inc", "adv_retry_handler"),
        (impl1, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_1.inc", "recycled_cb"),
        (impl1, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_1.inc", "runtime_stop_advertising"),
        (impl3, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_3.inc", "nrf_cs_pair_runtime_zephyr_set_radio_enabled"),
        (impl3, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_3.inc", "nrf_cs_pair_runtime_zephyr_is_radio_enabled"),
        (impl3, "nRF54L15/src/nrf_cs_pair_runtime_zephyr_impl_3.inc", "nrf_cs_pair_runtime_zephyr_service"),
    ]:
        body, line, _ = extract_function(src, fn)
        (out_dir / f"{fn}.inc").write_text(f'#line {line} "{rel}"\n{body}\n', encoding="utf-8")

    probe_c = r"""
#ifdef _MSC_VER
#pragma warning(disable:4152)
#endif
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nrf_cs_cycle_runtime.h"
#include "nrf_cs_pair_adapter.h"
#include "nrf_log_events.h"

#define ARG_UNUSED(x) (void)(x)
#define LOG_ERR(...) ((void)0)
#define LOG_WRN(...) ((void)0)
#define K_MSEC(x) (x)
#define NRF_CS_REFLECTOR_ADV_PARAM NULL
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define RUNTIME_EVENT_RADIO_DISABLED 18

struct bt_conn { int unused; };
struct k_work { int unused; };
struct k_work_delayable { struct k_work work; };
struct k_spinlock { int unused; };
typedef unsigned k_spinlock_key_t;
typedef int atomic_val_t;

static struct k_spinlock s_cycle_lock, s_event_queue_overflow_lock;
static nrf_cs_cycle_runtime_t s_cycle;
static bool s_cycle_radio_on, s_radio_disable_overflow_pending;
static nrf_cs_pair_adapter_t s_adapter;
static bool s_started = true, s_advertising, s_scanning;
static int s_radio_enabled = 0, s_adv_retry_pending, s_incoming_disconnect_pending, s_incoming_activity_seen;
static int s_disconnect_retry_request, s_event_wakeup_pending, s_reflector_procedure_active, s_incoming_activity_ms;
static int s_radio_session, s_adv_retry_session, s_disconnect_retry_pending, s_execute_pending;
static bool s_outgoing_connected;
static nrf_cs_node_id_t s_node_id = 0U;
static struct bt_conn *s_outgoing_conn, *s_incoming_conn;
static uint8_t s_service_data[3];
static const struct bt_data { int unused; } s_ad[1] = {{0}};
static struct k_work s_event_work;
static struct k_work_delayable s_adv_retry_work;

static bool s_overflow_error_pending;
static int s_adv_start_result;
static int s_adv_stop_result;
static int s_reschedule_result = 1;
static int s_submit_result = 1;
static unsigned s_submit_calls;
static bool s_controller_advertising;
static bool s_cycle_running;
static unsigned s_adv_cancel_calls;

static k_spinlock_key_t k_spin_lock(struct k_spinlock *l) { (void)l; return 0U; }
static void k_spin_unlock(struct k_spinlock *l, k_spinlock_key_t k) { (void)l; (void)k; }
static void atomic_set(int *v, int n) { *v = n; }
static int atomic_get(const int *v) { return *v; }
static bool atomic_cas(int *v, int o, int n) { if (*v == o) { *v = n; return true; } return false; }
static void bt_conn_unref(struct bt_conn *c) { (void)c; }
static int bt_conn_disconnect(struct bt_conn *c, uint8_t r) { (void)c; (void)r; return 0; }
static int bt_le_adv_start(const void *p, const void *a, size_t n, const void *s, size_t sn)
{ (void)p;(void)a;(void)n;(void)s;(void)sn; if (s_adv_start_result != 0) return s_adv_start_result; s_controller_advertising = true; return 0; }
static int bt_le_adv_stop(void) { if (s_adv_stop_result != 0) return s_adv_stop_result; s_controller_advertising = false; return 0; }
static uint32_t k_uptime_get_32(void) { return 1U; }
static int submit_cs_work(struct k_work *w) { (void)w; ++s_submit_calls; return s_submit_result; }
static int reschedule_cs_work(struct k_work_delayable *w, int ms) { (void)w;(void)ms; return s_reschedule_result; }
static int k_work_cancel_delayable(struct k_work_delayable *w) { (void)w; ++s_adv_cancel_calls; return 0; }
#define BT_HCI_ERR_REMOTE_USER_TERM_CONN 0x13
static int runtime_post_event(int t, const nrf_cs_step_t *s, uint32_t v, int st, struct bt_conn *c) { (void)t;(void)s;(void)v;(void)st;(void)c; return 0; }
bool nrf_cs_pair_runtime_zephyr_incoming_idle_ms(uint32_t *ms) { (void)ms; return false; }
void nrf_cs_cycle_runtime_peer_silent(nrf_cs_cycle_runtime_t *r, uint32_t ms) { (void)r;(void)ms; }
void nrf_cs_cycle_runtime_tick(nrf_cs_cycle_runtime_t *r) { (void)r; }
bool nrf_cs_cycle_runtime_running(const nrf_cs_cycle_runtime_t *r) { (void)r; return s_cycle_running; }
bool nrf_cs_cycle_runtime_take_start(nrf_cs_cycle_runtime_t *r, nrf_cs_step_t *s) { (void)r;(void)s; return false; }
void nrf_cs_cycle_runtime_start_result(nrf_cs_cycle_runtime_t *r, const nrf_cs_step_t *s, int res) { (void)r;(void)s;(void)res; }
int nrf_cs_pair_runtime_zephyr_execute(const nrf_cs_step_t *s, void *cb, void *ctx) { (void)s;(void)cb;(void)ctx; return 0; }
static void cycle_step_done(const nrf_cs_step_t *s, const nrf_cs_measurement_t *m, void *c) { (void)s;(void)m;(void)c; }
static void nrf_log_runtime_zephyr_append_event(uint16_t e, uint32_t a, uint32_t b) { (void)e;(void)a;(void)b; }

static int runtime_stop_advertising(void);
#include "runtime_start_advertising.inc"
#include "adv_retry_handler.inc"
#include "recycled_cb.inc"
#include "runtime_stop_advertising.inc"
#include "nrf_cs_pair_runtime_zephyr_set_radio_enabled.inc"
#include "nrf_cs_pair_runtime_zephyr_is_radio_enabled.inc"
#include "nrf_cs_pair_runtime_zephyr_service.inc"
#include "nrf_bootstrap_runtime_zephyr_cs_cycle_tick.inc"

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "ctrl";
    if (strcmp(mode, "ctrl") == 0) {
        s_adv_start_result = 0;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_radio_enabled == 1 && s_controller_advertising);
        s_cycle_running = false;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_radio_enabled == 0 && !s_controller_advertising);
        return 0;
    }
    if (strcmp(mode, "tdd_bug5") == 0) {
        s_adv_start_result = -ENOMEM;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        s_cycle_running = false;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        if (s_adv_cancel_calls == 0U) {
            fprintf(stderr, "BUG-5: stop did not cancel delayed adv_retry_work\n");
            return 1;
        }
        s_adv_start_result = 0;
        recycled_cb();
        adv_retry_handler(NULL);
        if (s_radio_enabled != 0 || s_controller_advertising) {
            fprintf(stderr, "BUG-5 PROVEN: radio_enabled=%d controller_advertising=%d after cycle stopped\n",
                    s_radio_enabled, (int)s_controller_advertising);
            return 1;
        }
        return 0;
    }
    if (strcmp(mode, "tdd_bug5_permanent_adv_error") == 0) {
        s_adv_start_result = -EINVAL;
        s_reschedule_result = 1;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_radio_enabled == 0 && !s_controller_advertising && !s_cycle_radio_on && s_adv_retry_pending == 0);
        return 0;
    }
    if (strcmp(mode, "tdd_bug5_retry_queue_failure") == 0) {
        s_adv_start_result = -ENOMEM;
        s_reschedule_result = -EBUSY;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_radio_enabled == 0 && !s_controller_advertising && !s_cycle_radio_on && s_adv_retry_pending == 0);
        return 0;
    }
    if (strcmp(mode, "tdd_bug5_permanent_adv_error") == 0) {
        s_adv_start_result = -EINVAL;
        s_reschedule_result = 1;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_radio_enabled == 0 && !s_controller_advertising && !s_cycle_radio_on && s_adv_retry_pending == 0);
        return 0;
    }
    if (strcmp(mode, "tdd_bug5_retry_queue_failure") == 0) {
        s_adv_start_result = -ENOMEM;
        s_reschedule_result = -EBUSY;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_radio_enabled == 0 && !s_controller_advertising && !s_cycle_radio_on && s_adv_retry_pending == 0);
        return 0;
    }
    if (strcmp(mode, "tdd_bug5_permanent_adv_error") == 0) {
        s_adv_start_result = -EINVAL;
        s_reschedule_result = 1;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_radio_enabled == 0 && !s_controller_advertising && !s_cycle_radio_on && s_adv_retry_pending == 0);
        return 0;
    }
    if (strcmp(mode, "tdd_bug5_retry_queue_failure") == 0) {
        s_adv_start_result = -ENOMEM;
        s_reschedule_result = -EBUSY;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_radio_enabled == 0 && !s_controller_advertising && !s_cycle_radio_on && s_adv_retry_pending == 0);
        return 0;
    }
    if (strcmp(mode, "tdd_bug5_stop_eio") == 0) {
        s_adv_start_result = 0;
        s_adv_stop_result = 0;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_cycle_radio_on && s_advertising && s_controller_advertising);
        s_adv_stop_result = -EIO;
        s_cycle_running = false;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_cycle_radio_on && s_advertising && s_controller_advertising);
        s_adv_stop_result = 0;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(!s_cycle_radio_on && !s_advertising && !s_controller_advertising);
        return 0;
    }
    if (strcmp(mode, "tdd_bug5_retry_einval_bootstrap") == 0) {
        s_adv_start_result = -ENOMEM;
        s_reschedule_result = 1;
        s_cycle_running = true;
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(s_cycle_radio_on && s_radio_enabled == 1 && s_adv_retry_pending == 1);
        s_adv_start_result = -EINVAL;
        adv_retry_handler(NULL);
        assert(s_radio_enabled == 0 && !s_advertising && s_adv_retry_pending == 0);
        nrf_bootstrap_runtime_zephyr_cs_cycle_tick();
        assert(!s_cycle_radio_on);
        return 0;
    }
    if (strcmp(mode, "tdd_bug5_repeated_disable_and_generation") == 0) {
        s_adv_start_result = -ENOMEM;
        s_reschedule_result = 1;
        assert(nrf_cs_pair_runtime_zephyr_set_radio_enabled(true) == 0);
        const int gen1 = s_radio_session;
        assert(nrf_cs_pair_runtime_zephyr_set_radio_enabled(true) == 0);
        assert(s_radio_session != gen1 && s_adv_retry_pending == 1);
        assert(nrf_cs_pair_runtime_zephyr_set_radio_enabled(false) == 0);
        assert(s_radio_enabled == 0 && s_adv_retry_pending == 0);
        s_adv_start_result = -EINVAL;
        adv_retry_handler(NULL);
        assert(s_radio_enabled == 0);
        return 0;
    }
    if (strcmp(mode, "tdd_followup_service_recovery") == 0) {
        struct bt_conn c = {0};
        s_outgoing_conn = &c;
        s_disconnect_retry_pending = 1;
        s_submit_calls = 0U;
        s_submit_result = -EBUSY;
        s_reschedule_result = -EBUSY;
        nrf_cs_pair_runtime_zephyr_service();
        assert(s_submit_calls == 1U && s_outgoing_conn == &c && s_disconnect_retry_pending == 1);
        s_submit_result = 1;
        nrf_cs_pair_runtime_zephyr_service();
        assert(s_submit_calls == 2U);
        s_outgoing_conn = NULL;
        s_disconnect_retry_pending = 0;
        return 0;
    }
    if (strcmp(mode, "tdd_service_overflow_terminal") == 0) {
        s_overflow_error_pending = true;
        s_submit_calls = 0U;
        s_submit_result = 1;
        nrf_cs_pair_runtime_zephyr_service();
        assert(s_submit_calls == 1U);
        s_overflow_error_pending = false;
        return 0;
    }
    if (strcmp(mode, "tdd_service_queued_wakeup") == 0) {
        s_event_wakeup_pending = 1;
        s_submit_calls = 0U;
        s_submit_result = 1;
        nrf_cs_pair_runtime_zephyr_service();
        assert(s_submit_calls == 1U && s_event_wakeup_pending == 0);
        return 0;
    }
    return 2;
}
"""
    (out_dir / "probe3.c").write_text(probe_c, encoding="utf-8")
    return build_probe_binary(
        "probe3_radio",
        [
            "nRF54L15/src/nrf_cs_pair_adapter.c",
            (out_dir / "probe3.c").relative_to(ROOT).as_posix(),
        ],
        ["nRF54L15/include", out_dir.relative_to(ROOT).as_posix()],
    )


def test_ctrl_bug5_radio_turns_off_after_clean_start(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "ctrl")


def test_tdd_bug5_radio_stays_enabled_after_adv_start_enomem_and_release(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "tdd_bug5")


def test_tdd_bug5_permanent_adv_error(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "tdd_bug5_permanent_adv_error")


def test_tdd_bug5_retry_queue_failure(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "tdd_bug5_retry_queue_failure")


def test_tdd_bug5_stop_eio_retries_in_bootstrap(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "tdd_bug5_stop_eio")


def test_tdd_bug5_retry_einval_propagates_to_bootstrap(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "tdd_bug5_retry_einval_bootstrap")


def test_tdd_bug5_repeated_disable_and_generation(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "tdd_bug5_repeated_disable_and_generation")


def test_tdd_followup_service_recovery(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "tdd_followup_service_recovery")


def test_tdd_service_overflow_terminal(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "tdd_service_overflow_terminal")


def test_tdd_service_queued_wakeup(probe3_exe: Path) -> None:
    assert_case_passes(probe3_exe, "tdd_service_queued_wakeup")


# =============================================================================
# Probe 4 (BUG-8): generate_next_boot_id() returns 1U when previous_boot_id == 1U
# =============================================================================
@pytest.fixture(scope="module")
def probe4_exe() -> Path:
    out_dir = BUILD_ROOT / "probe4_boot_id"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    log_zephyr = (ROOT / "nRF54L15/src/nrf_log_runtime_zephyr.c").read_text(encoding="utf-8")
    for fn in ("fallback_boot_id", "generate_boot_id", "generate_next_boot_id"):
        body, line, _ = extract_function(log_zephyr, fn)
        (out_dir / f"{fn}.inc").write_text(
            f'#line {line} "nRF54L15/src/nrf_log_runtime_zephyr.c"\n{body}\n',
            encoding="utf-8",
        )

    probe_c = r"""
#ifdef _MSC_VER
#pragma warning(disable:4152)
#endif
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nrf_log_events.h"
#include "nrf_log_ring.h"

static uint32_t s_cycles;
static int hwinfo_get_device_id(uint8_t *b, size_t n) { memset(b, 0, n); return (int)n; }
static uint32_t k_cycle_get_32(void) { return s_cycles; }
static int sys_csrand_get(void *b, size_t n) { (void)b; (void)n; return -EIO; }

#include "fallback_boot_id.inc"
#include "generate_boot_id.inc"
#include "generate_next_boot_id.inc"

static nrf_log_lock_key_t noop_lock(void *c) { (void)c; return 0U; }
static void noop_unlock(void *c, nrf_log_lock_key_t k) { (void)c; (void)k; }

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "ctrl";
    nrf_log_ring_t ring;
    nrf_log_lock_interface_t lock = {.lock = noop_lock, .unlock = noop_unlock};

    if (strcmp(mode, "ctrl") == 0) {
        s_cycles = 42U;
        assert(nrf_log_ring_init(&ring, 42U, 0U, &lock, generate_next_boot_id, &ring.boot_id) == NRF_LOG_ERROR_OK);
        assert(nrf_log_ring_test_set_next_seq(&ring, NRF_LOG_RING_ROLLOVER_SEQ) == NRF_LOG_ERROR_OK);
        nrf_log_error_t err = nrf_log_ring_append(&ring, NRF_LOG_SUBSYSTEM_LOG, NRF_LOG_SEVERITY_INFO,
                                                  NRF_LOG_EVENT_LOG_TEST_EVENT, 0U, 0U, 10U);
        assert(err == NRF_LOG_ERROR_OK && ring.boot_id == 43U);
        return 0;
    }
    if (strcmp(mode, "tdd_bug8") == 0) {
        s_cycles = 0U; /* hw_id(0) ^ cycles(0) == 0 -> fallback_boot_id() returns 1U */
        assert(nrf_log_ring_init(&ring, 1U, 0U, &lock, generate_next_boot_id, &ring.boot_id) == NRF_LOG_ERROR_OK);
        assert(nrf_log_ring_test_set_next_seq(&ring, NRF_LOG_RING_ROLLOVER_SEQ) == NRF_LOG_ERROR_OK);
        nrf_log_error_t err = nrf_log_ring_append(&ring, NRF_LOG_SUBSYSTEM_LOG, NRF_LOG_SEVERITY_INFO,
                                                  NRF_LOG_EVENT_LOG_TEST_EVENT, 0U, 0U, 10U);
        if (err != NRF_LOG_ERROR_OK || ring.boot_id == 1U) {
            fprintf(stderr, "BUG-8 PROVEN: rollover failed err=%d boot_id=%u\n", (int)err, ring.boot_id);
            return 1;
        }
        return 0;
    }
    if (strcmp(mode, "pdd_bug8") == 0) {
        uint64_t seed = UINT64_C(0x88882026);
        for (unsigned t = 0U; t < 100U; ++t) {
            uint32_t prev = (t == 0U) ? 1U : (uint32_t)((seed = seed * UINT64_C(6364136223846793005) + 1U) >> 32);
            if (prev == 0U) prev = 1U;
            s_cycles = prev;
            uint32_t next = generate_next_boot_id(&prev);
            if (next == 0U || next == prev) {
                fprintf(stderr, "PDD_FAIL BUG-8: seed=0x%llx prev=%u -> next=%u\n",
                        (unsigned long long)seed, prev, next);
                return 1;
            }
        }
        return 0;
    }
    return 2;
}
"""
    (out_dir / "probe4.c").write_text(probe_c, encoding="utf-8")
    return build_probe_binary(
        "probe4_boot_id",
        [
            "nRF54L15/src/nrf_upstream_protocol.c",
            "nRF54L15/src/nrf_log_protocol.c",
            "nRF54L15/src/nrf_log_ring.c",
            (out_dir / "probe4.c").relative_to(ROOT).as_posix(),
        ],
        ["nRF54L15/include", out_dir.relative_to(ROOT).as_posix()],
        defines=["NRF_LOG_RING_TEST_HOOKS"],
    )


def test_ctrl_bug8_boot_id_rollover_non_one(probe4_exe: Path) -> None:
    assert_case_passes(probe4_exe, "ctrl")


def test_tdd_bug8_boot_id_rollover_fails_when_prev_is_one(probe4_exe: Path) -> None:
    assert_case_passes(probe4_exe, "tdd_bug8")


def test_pdd_bug8_next_boot_id_always_distinct_and_nonzero(probe4_exe: Path) -> None:
    assert_case_passes(probe4_exe, "pdd_bug8")


# =============================================================================
# Probe 5 (BUG-10): Stale s_imu_calibration_completed_request_id
# =============================================================================
@pytest.fixture(scope="module")
def probe5_exe() -> Path:
    out_dir = BUILD_ROOT / "probe5_imu_cal"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    sensor_c = (ROOT / "nRF54L15/src/nrf_sensor_upstream_runtime_zephyr.c").read_text(encoding="utf-8")
    for fn in ("flush_completed_imu_calibration_refresh", "orientation_periodic_read", "handle_imu_calibration_request"):
        body, line, _ = extract_function(sensor_c, fn)
        (out_dir / f"{fn}.inc").write_text(
            f'#line {line} "nRF54L15/src/nrf_sensor_upstream_runtime_zephyr.c"\n{body}\n',
            encoding="utf-8",
        )

    probe_c = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nrf_imu_calibration.h"
#include "nrf_orientation.h"
#include "nrf_remote_sensor_runtime_zephyr.h"
#include "nrf_sensor_session.h"
#include "nrf_upstream_protocol.h"

typedef int k_spinlock_key_t;
struct k_spinlock { int unused; };
static struct k_spinlock s_session_lock;
static nrf_sensor_session_t s_session;
static struct { bool active; } s_pending_refresh;
static k_spinlock_key_t k_spin_lock(struct k_spinlock *l) { (void)l; return 0; }
static void k_spin_unlock(struct k_spinlock *l, k_spinlock_key_t k) { (void)l; (void)k; }

static nrf_remote_sensor_runtime_zephyr_t s_runtime;
static nrf_imu_calibration_t s_imu_calibration;
static uint32_t s_imu_calibration_request_id;
static uint32_t s_imu_calibration_completed_request_id;
static uint64_t s_next_orientation_due_ms;
static uint64_t s_now = 1000U;
static unsigned s_publish_calls;
static uint32_t s_last_publish_req_id;

static uint64_t runtime_uptime_ms(void) { return s_now; }
static void imu_filters_reset(void) {}
static void set_orientation_reference_axis(nrf_orientation_reference_axis_t a) { (void)a; }
static void orientation_advance_deadline(uint64_t ms) { s_next_orientation_due_ms = ms + 10U; }
void nrf_remote_sensor_runtime_zephyr_note_imu_read(nrf_remote_sensor_runtime_zephyr_t *r, bool f) { (void)r;(void)f; }
static bool imu_read_missed(bool f) { (void)f; return false; }
static bool filter_imu_sample(const nrf_imu_sample_t *s, uint64_t ms, nrf_imu_sample_t *o) { (void)ms; *o = *s; return true; }
static void orientation_feed_sample(const nrf_imu_sample_t *s, bool v, uint64_t ms)
{
    (void)s; (void)v; (void)ms;
    if (s_imu_calibration.capturing) {
        s_imu_calibration.capturing = false;
        s_imu_calibration.state = NRF_UPSTREAM_IMU_CALIBRATION_CALIBRATED;
        s_imu_calibration_completed_request_id = s_imu_calibration_request_id;
        s_imu_calibration_request_id = 0U;
    }
}
static void invalidate_sensor_references(bool i, bool e) { (void)i; (void)e; }
static bool publish_refresh(uint32_t req_id, const nrf_upstream_height_reference_t *h, bool imu_only)
{
    (void)h; (void)imu_only;
    if (s_pending_refresh.active) return false;
    ++s_publish_calls;
    s_last_publish_req_id = req_id;
    return true;
}
static int fake_read_imu(void *ctx, nrf_imu_sample_t *sample)
{
    (void)ctx;
    memset(sample, 0, sizeof(*sample));
    sample->accel_mg[2] = 1000;
    return 0;
}

#include "flush_completed_imu_calibration_refresh.inc"
#include "orientation_periodic_read.inc"
#include "handle_imu_calibration_request.inc"

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "ctrl";
    memset(&s_runtime, 0, sizeof(s_runtime));
    nrf_imu_calibration_init(&s_imu_calibration);
    s_runtime.core.sources.read_imu = fake_read_imu;
    s_publish_calls = 0U;
    s_last_publish_req_id = 0U;
    s_imu_calibration_request_id = 0U;
    s_imu_calibration_completed_request_id = 0U;

    if (strcmp(mode, "ctrl") == 0) {
        s_runtime.core.imu_ready = true;
        nrf_upstream_imu_calibrate_t req = {.request_id = 55U, .action = NRF_UPSTREAM_IMU_CALIBRATE_CAPTURE, .generation = 1U};
        handle_imu_calibration_request(&req);
        orientation_periodic_read();
        assert(s_publish_calls == 1U && s_last_publish_req_id == 55U && s_imu_calibration_completed_request_id == 0U);
        return 0;
    }
    if (strcmp(mode, "tdd_bug10") == 0) {
        /* Case A: !imu_ready when !s_pending_refresh.active -> published once, ID cleared. */
        s_pending_refresh.active = false;
        s_runtime.core.imu_ready = false;
        nrf_upstream_imu_calibrate_t req = {.request_id = 77U, .action = NRF_UPSTREAM_IMU_CALIBRATE_CAPTURE, .generation = 2U};
        handle_imu_calibration_request(&req);
        assert(s_publish_calls == 1U && s_last_publish_req_id == 77U);
        s_runtime.core.imu_ready = true;
        orientation_periodic_read();
        if (s_publish_calls != 1U || s_imu_calibration_completed_request_id != 0U) {
            fprintf(stderr, "BUG-10 PROVEN: spurious publish_refresh calls=%u last_req=%u stale_id=%u\n",
                    s_publish_calls, s_last_publish_req_id, s_imu_calibration_completed_request_id);
            return 1;
        }
        /* Case B: !imu_ready when s_pending_refresh.active -> ID preserved, flushed when refresh completes. */
        s_publish_calls = 0U;
        s_pending_refresh.active = true;
        s_runtime.core.imu_ready = false;
        nrf_upstream_imu_calibrate_t req2 = {.request_id = 88U, .action = NRF_UPSTREAM_IMU_CALIBRATE_CAPTURE, .generation = 3U};
        handle_imu_calibration_request(&req2);
        assert(s_publish_calls == 0U && s_imu_calibration_completed_request_id == 88U);
        s_pending_refresh.active = false;
        flush_completed_imu_calibration_refresh();
        if (s_publish_calls != 1U || s_last_publish_req_id != 88U || s_imu_calibration_completed_request_id != 0U) {
            fprintf(stderr, "BUG-10 (busy refresh): calls=%u last_req=%u id=%u\n",
                    s_publish_calls, s_last_publish_req_id, s_imu_calibration_completed_request_id);
            return 1;
        }
        return 0;
    }
    return 2;
}
"""
    (out_dir / "probe5.c").write_text(probe_c, encoding="utf-8")
    return build_probe_binary(
        "probe5_imu_cal",
        [
            "nRF54L15/src/nrf_imu_calibration.c",
            (out_dir / "probe5.c").relative_to(ROOT).as_posix(),
        ],
        ["nRF54L15/include", out_dir.relative_to(ROOT).as_posix()],
    )


def test_ctrl_bug10_imu_cal_normal_clear_clears_completed_id(probe5_exe: Path) -> None:
    assert_case_passes(probe5_exe, "ctrl")


def test_tdd_bug10_imu_cal_offline_leaves_stale_completed_request_id(probe5_exe: Path) -> None:
    assert_case_passes(probe5_exe, "tdd_bug10")
