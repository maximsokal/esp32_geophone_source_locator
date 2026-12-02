#pragma once

#include <stdint.h>

typedef enum {
    RUNTIME_TASK_CONTROL = 0,
} runtime_task_id_t;

typedef enum {
    RUNTIME_HEALTH_PHASE_IDLE = 0,
    RUNTIME_HEALTH_PHASE_WAITING,
} runtime_health_phase_t;

void runtime_observability_set_health_phase(runtime_task_id_t task, runtime_health_phase_t phase);
void runtime_observability_beat(runtime_task_id_t task, uint32_t seq);
void runtime_observability_log_snapshot(const char *tag);
void runtime_observability_stop(void);
