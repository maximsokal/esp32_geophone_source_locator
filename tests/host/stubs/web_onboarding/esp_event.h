#pragma once
/* The real app_events.h only needs the event base type from here. */
typedef const char *esp_event_base_t;
#define ESP_EVENT_DECLARE_BASE(id) extern esp_event_base_t const id
typedef void *esp_event_loop_handle_t;
