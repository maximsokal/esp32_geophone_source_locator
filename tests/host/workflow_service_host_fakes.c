#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "object_store.h"
#include "workflow_service_host_fakes.h"

unsigned workflow_test_scan_calls;
bool workflow_test_scan_present;
bool workflow_test_scan_read_failed;
unsigned workflow_test_settings_read_calls;
bool workflow_test_staged_scan_present;
bool workflow_test_session_scan_present;
esp_err_t workflow_test_location_save_result;
unsigned workflow_test_location_save_calls;
object_store_location_t workflow_test_saved_location;
char workflow_test_saved_location_object_id[16];
esp_err_t workflow_test_settings_error;
const char *workflow_test_settings_json;
esp_err_t workflow_test_settings_save_result;
unsigned workflow_test_settings_save_calls;
char workflow_test_saved_settings[1024];
char workflow_test_saved_object_id[16];
bool workflow_test_saved_settings_valid;
localization_job_status_t workflow_test_job_status;
esp_err_t workflow_test_job_submit_result;
unsigned workflow_test_job_submit_calls;
uint32_t workflow_test_next_job_id;
localization_calculate_config_t workflow_test_submitted_config;
uint32_t workflow_test_submitted_budget_ms;
char workflow_test_submitted_object_id[16];
char workflow_test_submitted_session_id[16];

static const char s_valid_settings[] =
    "{\"propagation_speed_mps\":340,\"propagation_speed_uncertainty_mps\":5,"
    "\"propagation_model_name\":\"tap_calibrated\",\"timing_uncertainty_us\":2000,"
    "\"noise_window_samples\":50,\"sta_window_samples\":5,\"lta_window_samples\":50,"
    "\"sta_lta_trigger_ratio\":3.5,\"refine_lookback_samples\":10,"
    "\"refine_lookahead_samples\":10,\"refine_amplitude_fraction\":0.5,"
    "\"snr_signal_window_samples\":50,\"minimum_snr\":2,"
    "\"semblance_window_half_span_samples\":25}";

void workflow_service_host_fakes_reset(void)
{
    workflow_test_scan_read_failed = false;
    workflow_test_scan_calls = 0U;
    workflow_test_scan_present = false;
    workflow_test_staged_scan_present = false;
    workflow_test_session_scan_present = false;
    workflow_test_location_save_result = ESP_OK;
    workflow_test_location_save_calls = 0U;
    memset(&workflow_test_saved_location, 0, sizeof(workflow_test_saved_location));
    workflow_test_saved_location_object_id[0] = '\0';
    workflow_test_settings_error = ESP_OK;
    workflow_test_settings_json = s_valid_settings;
    workflow_test_settings_save_result = ESP_OK;
    workflow_test_settings_save_calls = 0U;
    workflow_test_saved_settings[0] = '\0';
    workflow_test_saved_object_id[0] = '\0';
    workflow_test_saved_settings_valid = false;
    memset(&workflow_test_job_status, 0, sizeof(workflow_test_job_status));
    workflow_test_job_status.state = LOCALIZATION_JOB_IDLE;
    workflow_test_job_submit_result = ESP_OK;
    workflow_test_job_submit_calls = 0U;
    workflow_test_next_job_id = 100U;
    memset(&workflow_test_submitted_config, 0, sizeof(workflow_test_submitted_config));
    workflow_test_submitted_budget_ms = 0U;
    workflow_test_submitted_object_id[0] = '\0';
    workflow_test_submitted_session_id[0] = '\0';
    workflow_test_saved_pairs_calls = 0U;
    workflow_test_saved_pairs_result = ESP_OK;
    memset(&workflow_test_saved_pairs, 0, sizeof(workflow_test_saved_pairs));
}

esp_err_t object_store_scan_present(const char *object_id, const char *session_id, bool *present_out)
{
    assert(object_id != NULL && present_out != NULL);
    ++workflow_test_scan_calls;
    if (workflow_test_scan_read_failed) return ESP_ERR_INVALID_STATE;
    *present_out = workflow_test_scan_present || (session_id != NULL && session_id[0] == '\0'
        ? workflow_test_staged_scan_present
        : workflow_test_session_scan_present);
    return ESP_OK;
}

esp_err_t object_store_set_location(const char *object_id, const object_store_location_t *location)
{
    assert(object_id != NULL && location != NULL);
    ++workflow_test_location_save_calls;
    if (workflow_test_location_save_result != ESP_OK) return workflow_test_location_save_result;
    workflow_test_saved_location = *location;
    (void)snprintf(workflow_test_saved_location_object_id,
        sizeof(workflow_test_saved_location_object_id), "%s", object_id);
    return ESP_OK;
}

esp_err_t object_store_get_calc_settings_json(const char *object_id, char **json_out)
{
    assert(object_id != NULL && json_out != NULL);
    ++workflow_test_settings_read_calls;
    *json_out = NULL;
    if (workflow_test_settings_error != ESP_OK) return workflow_test_settings_error;
    const char *settings = workflow_test_saved_settings_valid
        ? workflow_test_saved_settings : workflow_test_settings_json;
    if (settings == NULL) return ESP_ERR_NOT_FOUND;
    const size_t size = strlen(settings) + 1U;
    *json_out = malloc(size);
    if (*json_out == NULL) return ESP_ERR_NO_MEM;
    memcpy(*json_out, settings, size);
    return ESP_OK;
}

esp_err_t object_store_get_calc_settings_json_cached(const char *object_id, char **json_out)
{
    return object_store_get_calc_settings_json(object_id, json_out);
}

esp_err_t object_store_set_calc_settings_json(const char *object_id, const char *json)
{
    assert(object_id != NULL && json != NULL);
    ++workflow_test_settings_save_calls;
    if (workflow_test_settings_save_result != ESP_OK) return workflow_test_settings_save_result;
    if (strlen(json) >= sizeof(workflow_test_saved_settings)) return ESP_ERR_INVALID_ARG;
    (void)snprintf(workflow_test_saved_object_id, sizeof(workflow_test_saved_object_id), "%s", object_id);
    (void)snprintf(workflow_test_saved_settings, sizeof(workflow_test_saved_settings), "%s", json);
    workflow_test_saved_settings_valid = true;
    return ESP_OK;
}

esp_err_t localization_job_init(void) { return ESP_OK; }

esp_err_t localization_job_submit(
    const char *object_id,
    const char *session_id,
    const localization_calculate_config_t *config,
    uint32_t budget_ms,
    uint32_t *job_id_out)
{
    assert(object_id != NULL && session_id != NULL && config != NULL);
    ++workflow_test_job_submit_calls;
    if (workflow_test_job_submit_result != ESP_OK) return workflow_test_job_submit_result;
    uint32_t id = ++workflow_test_next_job_id;
    if (id == 0U) id = ++workflow_test_next_job_id;
    workflow_test_job_status = (localization_job_status_t){
        .state = LOCALIZATION_JOB_QUEUED,
        .job_id = id,
    };
    (void)snprintf(workflow_test_job_status.object_id,
        sizeof(workflow_test_job_status.object_id), "%s", object_id);
    (void)snprintf(workflow_test_job_status.session_id,
        sizeof(workflow_test_job_status.session_id), "%s", session_id);
    workflow_test_submitted_config = *config;
    workflow_test_submitted_budget_ms = budget_ms;
    (void)snprintf(workflow_test_submitted_object_id,
        sizeof(workflow_test_submitted_object_id), "%s", object_id);
    (void)snprintf(workflow_test_submitted_session_id,
        sizeof(workflow_test_submitted_session_id), "%s", session_id);
    if (job_id_out != NULL) *job_id_out = id;
    return ESP_OK;
}

void localization_job_get_status(localization_job_status_t *status_out)
{
    assert(status_out != NULL);
    *status_out = workflow_test_job_status;
}

static object_store_layout_t stored_proposal;
void workflow_test_clear_proposal(void)
{
    stored_proposal = (object_store_layout_t){0};
}

esp_err_t object_store_layout_read(const char *id, object_store_layout_t *out)
{
    assert(id && *id);
    *out = stored_proposal;
    return ESP_OK;
}

esp_err_t object_store_layout_save(const char *id, object_store_layout_t *in)
{
    assert(id && *id);
    if (in->revision != stored_proposal.revision) return ESP_ERR_INVALID_STATE;
    ++in->revision;
    stored_proposal = *in;
    return ESP_OK;
}

esp_err_t object_store_get_profile_cached(const char *object_id, object_store_profile_t *profile)
{
    (void)object_id;
    for (size_t i = 0U; i < OBJECT_STORE_POD_COUNT; ++i) profile->cable_lengths_m[i] = 5.0f;
    profile->cable_lengths_m[1] = 16.3f; /* 16299.999... in single precision */
    profile->cable_lengths_m[2] = 8.03f; /* historical hundredths */
    return ESP_OK;
}

object_store_cs_pairs_t workflow_test_saved_pairs;
unsigned workflow_test_saved_pairs_calls;
esp_err_t workflow_test_saved_pairs_result;
esp_err_t object_store_set_ranging_pairs(const char *object_id, const object_store_cs_pairs_t *pairs)
{
    (void)object_id;
    ++workflow_test_saved_pairs_calls;
    if (workflow_test_saved_pairs_result != ESP_OK) return workflow_test_saved_pairs_result;
    workflow_test_saved_pairs = *pairs;
    return ESP_OK;
}

#include "seismic_recorder_tag_layout.h"
#include "nrf_topology_service.h"
seismic_recorder_tag_layout_t workflow_test_tags;
nrf_topology_ranging_geometry_t workflow_test_confirmed;
esp_err_t seismic_recorder_read_session_tag_layout(const char *object_id, const char *session_id,
    seismic_recorder_tag_layout_t *layout)
{
    assert(object_id && session_id && !session_id[0]);
    *layout = workflow_test_tags;
    return layout->available ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t nrf_topology_service_accept_layout(
    const char *object_id, const nrf_topology_snapshot_t *topology,
    const nrf_topology_ranging_geometry_t *geometry, const uint32_t *limits_mm,
    uint16_t reference_generation, uint64_t revision_ms, uint64_t accepted_at_ms, bool from_tags,
    uint64_t started_at_ms, uint64_t updated_at_ms)
{
    (void)reference_generation;
    (void)revision_ms;
    (void)accepted_at_ms;
    (void)from_tags;
    (void)started_at_ms;
    (void)updated_at_ms;
    assert(object_id && topology && geometry && limits_mm);
    workflow_test_confirmed = *geometry;
    return ESP_OK;
}
