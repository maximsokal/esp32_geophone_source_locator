#pragma once

#include <stdbool.h>
#include "geophone_calibration.h"

/* Only the split PB2 harness has the local DAC bus and the eight ADC inputs. */
#if CONFIG_APP_SPLIT_SENSOR_I2C && CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE && !CONFIG_APP_PB2_BENCH_WITHOUT_BOARD
#define GEO_CAL_BOARD 1
void geo_cal_init(void);
void geo_cal_start(void);
void geo_cal_reset(void);
bool geo_cal_running(void);
bool geo_cal_poll(void);
#else
#define GEO_CAL_BOARD 0
static inline void geo_cal_init(void) {}
static inline void geo_cal_start(void) {}
static inline void geo_cal_reset(void) {}
static inline bool geo_cal_running(void) { return false; }
static inline bool geo_cal_poll(void) { return false; }
#endif
