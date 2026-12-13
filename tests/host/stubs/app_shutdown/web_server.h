#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t web_server_stop(void);
void web_server_close_mutation_gate(void);
bool web_server_mutations_pending(void);
