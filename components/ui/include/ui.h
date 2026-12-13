#pragma once

#include <stdbool.h>

#include "esp_err.h"

#include "keypad.h"


/*
 * Start LVGL immediately after the physical display is initialized
 * and show the boot/status screen used during service bring-up.
 */
esp_err_t ui_boot_init(void);


void ui_boot_set_stage(
    const char *stage
);


void ui_boot_show_error(
    const char *message
);

void ui_boot_show_storage_recovery(
    const char *reason,
    const char *technical_code,
    const char *warning,
    const char *primary_hint,
    const char *retry_hint,
    const char *cancel_hint
);

void ui_boot_show_format_progress(unsigned percent);

void ui_boot_show_recovery_result(
    bool success,
    bool formatted,
    const char *error_name
);


/*
 * Switch from the boot screen to the interactive application UI.
 */
esp_err_t ui_init(void);


void ui_shutdown(void);

/* Detach the interactive UI while keeping the display available for the shutdown status. */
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


void ui_handle_keypad_event(
    keypad_key_t key,
    void *user_context
);
