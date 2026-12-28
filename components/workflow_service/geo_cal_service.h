#pragma once

#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif
#endif

#include <stdbool.h>
#include "geophone_calibration.h"

/* Only the split PB2 harness has the local DAC bus and the eight ADC inputs. */
#if CONFIG_APP_SPLIT_SENSOR_I2C && CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE && !CONFIG_APP_PB2_BENCH_WITHOUT_BOARD
#define GEO_CAL_BOARD 1
void geo_cal_init(void);
void geo_cal_start(void);
void geo_cal_reset(void);
bool geo_cal_running(void);
bool geo_cal_is_safe(void);
bool geo_cal_blocks_placement(void);
bool geo_cal_retry_available(void);
bool geo_cal_poll(void);
#else
#define GEO_CAL_BOARD 0
static inline void geo_cal_init(void) {}
static inline void geo_cal_start(void) {}
static inline void geo_cal_reset(void) {}
static inline bool geo_cal_running(void) { return false; }
static inline bool geo_cal_is_safe(void) { return true; }
static inline bool geo_cal_blocks_placement(void) { return false; }
static inline bool geo_cal_retry_available(void) { return false; }
static inline bool geo_cal_poll(void) { return false; }
#endif
