#pragma once

#include <stdint.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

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
