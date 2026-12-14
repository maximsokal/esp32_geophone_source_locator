#pragma once

#include <stdbool.h>

#include "workflow_core.h"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

static inline bool ui_live_step(workflow_step_t step)
{
#if CONFIG_PB2_ADC_OWNER_BEAGLE
    if (step == WORKFLOW_STEP_SENSOR_CHECK) return true;
#endif
    return step == WORKFLOW_STEP_RANGING_RESULT;
}

typedef enum {
    UI_MEASUREMENTS_ROUTE_ALLOW = 0,
    UI_MEASUREMENTS_ROUTE_WORKFLOW,
    UI_MEASUREMENTS_ROUTE_OBJECT_PICKER
} ui_measurements_route_t;

ui_measurements_route_t ui_measurements_route_decide(
    workflow_step_t workflow_step,
    bool has_active_object);

/* Steps where the live view is only for listening: OK/RIGHT must not start a recording from it. */
bool ui_measurements_listen_only(workflow_step_t workflow_step);

typedef enum {
    UI_MEASUREMENTS_EXIT_HOME = 0,
    UI_MEASUREMENTS_EXIT_WORKFLOW
} ui_measurements_exit_t;

/* A live view opened from a workflow step hands the operator back to that step; any other entry returns HOME. */
static inline ui_measurements_exit_t ui_measurements_exit_destination(bool listen_only)
{
    return listen_only ? UI_MEASUREMENTS_EXIT_WORKFLOW : UI_MEASUREMENTS_EXIT_HOME;
}
