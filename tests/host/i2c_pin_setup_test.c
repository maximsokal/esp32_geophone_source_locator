#include <assert.h>
#include <stdbool.h>

typedef int esp_err_t;
typedef int gpio_num_t;
enum { ESP_OK = 0, PIN_FUNC_GPIO = 2 };
static int fail_at, calls;
static bool want_pullup;

static esp_err_t step(int pin, int number)
{
    ++calls;
    assert(pin == 9 && calls == number);
    return calls == fail_at ? 100 + number : ESP_OK;
}

static int gpio_set_level(int pin, int value) { assert(value == 1); return step(pin, 1); }
static int gpio_input_enable(int pin) { return step(pin, 2); }
static int gpio_od_enable(int pin) { return step(pin, 3); }
static int gpio_pullup_en(int pin) { assert(want_pullup); return step(pin, 4); }
static int gpio_pullup_dis(int pin) { assert(!want_pullup); return step(pin, 4); }
static int gpio_pulldown_dis(int pin) { return step(pin, 5); }
static int gpio_func_sel(int pin, int fn) { assert(fn == PIN_FUNC_GPIO); return step(pin, 6); }

#include "i2c_pin_setup.h"

int main(void)
{
    for (int pull = 0; pull <= 1; ++pull) {
        want_pullup = pull != 0;
        for (fail_at = 0; fail_at <= 6; ++fail_at) {
            calls = 0;
            int rc = i2c_setup_open_drain_pin(9, want_pullup);
            assert(rc == (fail_at ? 100 + fail_at : ESP_OK));
            assert(calls == (fail_at ? fail_at : 6));
        }
    }
    return 0;
}
