#pragma once

#include <stdbool.h>

void ui_prepare_shutdown(void);
typedef enum {
    UI_SHUTDOWN_SAVING,
    UI_SHUTDOWN_STOPPING_SERVICES,
    UI_SHUTDOWN_WAITING_FOR_PB2,
    UI_SHUTDOWN_PB2_BLOCKED,
    UI_SHUTDOWN_WRITES_BLOCKED,
    UI_SHUTDOWN_EMERGENCY_ARMED,
    UI_SHUTDOWN_CONFIRMED,
} ui_shutdown_stage_t;
void ui_show_shutdown_progress(ui_shutdown_stage_t stage);
void ui_shutdown(void);
