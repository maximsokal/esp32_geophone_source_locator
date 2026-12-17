#pragma once

#include <stdint.h>
#include <stdbool.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

/* Remote storage builds never pull an archive over the board link for local DSP. */
#if defined(ESP_PLATFORM) && CONFIG_PB2_REMOTE_STORAGE
#define LOCALIZATION_PB2_ARCHIVE_REQUIRED 1
bool localization_pb2_archive_available(void);
#else
#define LOCALIZATION_PB2_ARCHIVE_REQUIRED 0
static inline bool localization_pb2_archive_available(void) { return false; }
#endif

static inline bool localization_archive_can_run(uint32_t rate, uint32_t esp_limit, bool pb2_required, bool pb2_available)
{
    return pb2_required ? pb2_available : rate <= esp_limit;
}

/* Four-channel frame + four floats + index + validity. The runtime free
 * block can lower this one-second configuration ceiling further. */
static inline uint32_t localization_archive_max_rate_hz(void)
{
#ifdef CONFIG_LOCALIZATION_ANALYSIS_PSRAM_BUDGET_KB
    return CONFIG_LOCALIZATION_ANALYSIS_PSRAM_BUDGET_KB * 1024U / 49U;
#else
    return 3072U * 1024U / 49U;
#endif
}
