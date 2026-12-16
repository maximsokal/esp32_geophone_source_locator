/* Run the actual HIL polling loop against a delayed production-shaped snapshot. */
#include <assert.h>
#include "freertos/task.h"
#include "nrf_topology_service.h"

#define NRF_UPSTREAM_NODE_ID_UNASSIGNED 255U
typedef uint8_t nrf_cs_failure_reason_t;
static TickType_t ticks;
static unsigned polls, requests, stops;
static bool stale_only;

TickType_t xTaskGetTickCount(void) { return ticks; }
static void vTaskDelay(TickType_t duration) { ticks += duration; }
static esp_err_t nrf_topology_service_start(void) { return ESP_OK; }
static void nrf_topology_service_stop(void) { ++stops; }
esp_err_t nrf_topology_service_get_snapshot(nrf_topology_snapshot_t *snapshot)
{
    *snapshot = (nrf_topology_snapshot_t){.main = {.state = NRF_TOPOLOGY_NODE_ASSIGNED},
        .remotes = {{.node_id = 1, .state = NRF_TOPOLOGY_NODE_ASSIGNED}}};
    return ESP_OK;
}
esp_err_t nrf_topology_service_request_cs_cycle(const nrf_cs_policy_t *policy)
{
    assert(policy != NULL);
    ++requests;
    polls = 0;
    return ESP_OK;
}
esp_err_t nrf_topology_service_get_cs_cycle(nrf_cs_cycle_snapshot_t *snapshot)
{
    ++polls;
    *snapshot = (nrf_cs_cycle_snapshot_t){.cycle_id = stale_only || polls < 3 ? 42 : 43,
        .complete = true, .pair_count = 1, .pairs = {{.node_b = 1, .state = NRF_CS_PAIR_VALID}}};
    return ESP_OK;
}
#include "../target/nrf_cs_accuracy_hil/main/nrf_cs_accuracy_hil.c"

int main(void)
{
    assert(wait_for_cycle(42) && polls == 3);
    stale_only = true;
    app_main();
    assert(requests == 1 && stops == 1);
    assert(ticks >= pdMS_TO_TICKS(NRF_CS_ACCURACY_HIL_CYCLE_TIMEOUT_MS));
    return 0;
}
