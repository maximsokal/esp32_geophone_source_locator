#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Cross the topology fake boundary using scalar values only. The workflow stubs and
 * production scheduler deliberately have different pair record layouts. */
typedef struct {
    uint8_t a, b;
    bool valid;
    int32_t mm;
} workflow_cycle_pair_t;

bool workflow_cycle_fixture(uint32_t timeout_ms, uint8_t attempts, uint16_t min_confidence,
    uint8_t samples, bool full, bool relay, bool both, bool timeout, uint16_t measured_confidence,
    workflow_cycle_pair_t pairs[6]);
