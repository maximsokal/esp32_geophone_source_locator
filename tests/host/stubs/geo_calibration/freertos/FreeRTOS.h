#pragma once
#include <assert.h>
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) assert(++*(p) == 1)
#define portEXIT_CRITICAL(p) assert(--*(p) == 0)
