#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM 1U
#define MALLOC_CAP_8BIT 2U
#define heap_caps_calloc(n, size, caps) calloc((n), (size))
#define heap_caps_free free
