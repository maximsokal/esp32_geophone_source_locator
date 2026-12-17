#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "tca9548a_mux.h"
#include "tca9548a_mux_i2c_bus.h"
#include "sensor_bus.h"

typedef struct {
    uint8_t control;
    unsigned write_calls;
    unsigned read_calls;
    unsigned fail_write_call;
    unsigned second_fail_write_call;
    unsigned fail_read_call;
    unsigned second_fail_read_call;
    unsigned forced_read_call;
    uint8_t forced_read_value;
    unsigned forced_read_call2;
    uint8_t forced_read_value2;
} fake_io_t;

static esp_err_t fake_write(
    void *context,
    uint8_t address,
    uint8_t value,
    tca9548a_mux_phase_t phase,
    int channel)
{
    fake_io_t *io = context;
    (void)address;
    (void)phase;
    (void)channel;
    assert(io != NULL);
    ++io->write_calls;
    if (io->fail_write_call == io->write_calls ||
        io->second_fail_write_call == io->write_calls) {
        return ESP_FAIL;
    }
    io->control = value;
    return ESP_OK;
}

static esp_err_t fake_read(
    void *context,
    uint8_t address,
    uint8_t *value,
    uint8_t expected,
    tca9548a_mux_phase_t phase,
    int channel)
{
    fake_io_t *io = context;
    (void)address;
    (void)expected;
    (void)phase;
    (void)channel;
    assert(io != NULL);
    assert(value != NULL);
    ++io->read_calls;
    if (io->fail_read_call == io->read_calls ||
        io->second_fail_read_call == io->read_calls) {
        return ESP_ERR_TIMEOUT;
    }
    if (io->forced_read_call == io->read_calls) {
        *value = io->forced_read_value;
    }
    else if (io->forced_read_call2 == io->read_calls) {
        *value = io->forced_read_value2;
    }
    else {
        *value = io->control;
    }
    return ESP_OK;
}

static tca9548a_mux_t make_mux(fake_io_t *io)
{
    tca9548a_mux_t mux;
    const tca9548a_mux_io_t ops = {
        .write_control = fake_write,
        .read_control = fake_read,
        .context = io,
    };
    assert(tca9548a_mux_init(&mux, &ops) == ESP_OK);
    return mux;
}

static void assert_mux_state(
    const tca9548a_mux_t *mux,
    tca9548a_mux_state_t expected
)
{
    const tca9548a_mux_state_t actual = tca9548a_mux_get_state(mux);
    assert(actual == expected);
}


static int s_i2c_device_token;
static uint8_t s_i2c_control;
static unsigned s_i2c_write_calls;
static unsigned s_i2c_read_calls;

esp_err_t sensor_bus_write_byte(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    uint8_t data
)
{
    assert(device == &s_i2c_device_token);
    assert(mem_address == NULL_I2C_MEM_ADDR);
    ++s_i2c_write_calls;
    s_i2c_control = data;
    return ESP_OK;
}

esp_err_t sensor_bus_read_byte(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    uint8_t *data
)
{
    assert(device == &s_i2c_device_token);
    assert(mem_address == NULL_I2C_MEM_ADDR);
    assert(data != NULL);
    ++s_i2c_read_calls;
    *data = s_i2c_control;
    return ESP_OK;
}

static void test_i2c_bus_adapter_uses_control_byte_without_register_address(void)
{
    s_i2c_control = 0U;
    s_i2c_write_calls = 0U;
    s_i2c_read_calls = 0U;

    tca9548a_mux_t mux;
    assert(tca9548a_mux_bind_i2c_bus(
        &mux, &s_i2c_device_token, 0x70U) == ESP_OK);
    assert(tca9548a_mux_select(&mux, 6U) == ESP_OK);
    assert(s_i2c_control == 0x40U);
    assert(s_i2c_write_calls == 2U);
    assert(s_i2c_read_calls == 2U);
}

static void test_select_closes_then_opens_one_channel(void)
{
    fake_io_t io = {0};
    tca9548a_mux_t mux = make_mux(&io);

    assert(tca9548a_mux_select(&mux, 3U) == ESP_OK);
    assert(io.write_calls == 2U);
    assert(io.read_calls == 2U);
    assert(io.control == 0x08U);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_SELECTED);
    assert(tca9548a_mux_get_selected_channel(&mux) == 3);
}

static void test_invalid_channel_does_not_touch_bus(void)
{
    fake_io_t io = {0};
    tca9548a_mux_t mux = make_mux(&io);

    assert(tca9548a_mux_select(&mux, 8U) == ESP_ERR_INVALID_ARG);
    assert(io.write_calls == 0U);
    assert(io.read_calls == 0U);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_FAULT);
}

static void test_selection_write_failure_recovers_closed(void)
{
    fake_io_t io = {
        .fail_write_call = 2U,
    };
    tca9548a_mux_t mux = make_mux(&io);

    assert(tca9548a_mux_select(&mux, 2U) == ESP_FAIL);
    assert(io.write_calls == 3U);
    assert(io.read_calls == 2U);
    assert(io.control == 0U);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_CLOSED);
    assert(tca9548a_mux_get_fault_reason(&mux) == TCA9548A_MUX_FAULT_NONE);
    assert(tca9548a_mux_get_selected_channel(&mux) == -1);
}

static void test_selection_readback_mismatch_recovers_closed(void)
{
    fake_io_t io = {
        .forced_read_call = 2U,
        .forced_read_value = 0x4U,
    };
    tca9548a_mux_t mux = make_mux(&io);

    assert(tca9548a_mux_select(&mux, 1U) == ESP_ERR_INVALID_RESPONSE);
    assert(io.write_calls == 3U);
    assert(io.read_calls == 3U);
    assert(io.control == 0U);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_CLOSED);
}

static void test_failed_recovery_leaves_fault(void)
{
    fake_io_t io = {
        .fail_write_call = 2U,
        .second_fail_write_call = 3U,
    };
    tca9548a_mux_t mux = make_mux(&io);

    assert(tca9548a_mux_select(&mux, 5U) == ESP_FAIL);
    assert(io.write_calls == 3U);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_FAULT);
    assert(tca9548a_mux_get_selected_channel(&mux) == -1);
}

static void test_close_first_verify_timeout_retry_ok_returns_ok(void)
{
    fake_io_t io = {
        .fail_read_call = 1U,
    };
    tca9548a_mux_t mux = make_mux(&io);

    assert(tca9548a_mux_close(&mux) == ESP_OK);
    assert(io.write_calls == 2U);
    assert(io.read_calls == 2U);
    assert(io.control == 0U);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_CLOSED);
}

static void test_close_both_verifies_fail_latches_fault(void)
{
    fake_io_t io = {
        .fail_read_call = 1U,
        .second_fail_read_call = 2U,
    };
    tca9548a_mux_t mux = make_mux(&io);

    assert(tca9548a_mux_close(&mux) == ESP_ERR_TIMEOUT);
    assert(io.write_calls == 2U);
    assert(io.read_calls == 2U);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_FAULT);
    assert(tca9548a_mux_get_fault_reason(&mux) == TCA9548A_MUX_FAULT_VERIFY_TIMEOUT);
}

static void test_close_wrong_readback_latches_fault(void)
{
    fake_io_t io = {
        .forced_read_call = 1U,
        .forced_read_value = 0x04U,
        .forced_read_call2 = 2U,
        .forced_read_value2 = 0x04U,
    };
    tca9548a_mux_t mux = make_mux(&io);

    assert(tca9548a_mux_close(&mux) == ESP_ERR_INVALID_RESPONSE);
    assert(io.write_calls == 2U);
    assert(io.read_calls == 2U);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_FAULT);
    assert(tca9548a_mux_get_fault_reason(&mux) == TCA9548A_MUX_FAULT_READBACK_MISMATCH);
}

static void test_successful_close_auto_clears_prior_mux_fault(void)
{
    fake_io_t io = {
        .fail_read_call = 1U,
        .second_fail_read_call = 2U,
    };
    tca9548a_mux_t mux = make_mux(&io);
    assert(tca9548a_mux_close(&mux) == ESP_ERR_TIMEOUT);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_FAULT);

    io.fail_read_call = 0U;
    io.second_fail_read_call = 0U;
    assert(tca9548a_mux_close(&mux) == ESP_OK);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_CLOSED);
}

static void test_reset_requires_closed_readback(void)
{
    fake_io_t io = {0};
    tca9548a_mux_t mux = make_mux(&io);
    assert(tca9548a_mux_select(&mux, 2U) == ESP_OK);
    io.fail_write_call = io.write_calls + 1U;
    io.second_fail_write_call = io.write_calls + 2U;
    assert(tca9548a_mux_close(&mux) == ESP_FAIL && io.control == 0x04U);
    assert(mux.possible_channel == 2);
    const unsigned writes = io.write_calls;
    assert(tca9548a_mux_verify_reset(&mux) == ESP_ERR_INVALID_RESPONSE);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_FAULT);
    io.control = 0U; /* Independent GPIO event clears the disconnected switch. */
    assert(tca9548a_mux_verify_reset(&mux) == ESP_OK);
    assert_mux_state(&mux, TCA9548A_MUX_STATE_CLOSED);
    assert(mux.possible_channel == -1 && io.write_calls == writes);
}

/* Model check: random I2C faults on every control-byte transfer. A fault may hit before the byte reaches the device
 * (not applied) or after it (applied, error reported anyway: an ACK lost to a timeout). Yield errors never touch the bus.
 * Whatever the driver reports must be true of the device: CLOSED means no channel is open, SELECTED(ch) means at most
 * that channel is open, and a successful select means exactly that channel is open. */
typedef struct { uint8_t reg; uint32_t seed; unsigned fault_pct; } model_io_t;
static uint32_t model_rand(model_io_t *m) { m->seed = m->seed * 1103515245U + 12345U; return m->seed >> 8U; }
static esp_err_t model_fault(model_io_t *m, bool *applied)
{
    *applied = true;
    if (model_rand(m) % 100U >= m->fault_pct) return ESP_OK;
    switch (model_rand(m) % 4U) {
    case 0: *applied = false; return ESP_FAIL;
    case 1: return ESP_ERR_TIMEOUT;                       /* reached the device, the ACK did not come back */
    case 2: *applied = false; return SENSOR_BUS_ERR_MUTEX_BUSY;
    default: *applied = false; return SENSOR_BUS_ERR_OWNER_HOLD_BUDGET;
    }
}
static esp_err_t model_write(void *context, uint8_t address, uint8_t value, tca9548a_mux_phase_t phase, int channel)
{
    (void)address; (void)phase; (void)channel;
    model_io_t *m = context;
    bool applied;
    const esp_err_t err = model_fault(m, &applied);
    if (applied) m->reg = value;
    return err;
}
static esp_err_t model_read(void *context, uint8_t address, uint8_t *value, uint8_t expected, tca9548a_mux_phase_t phase,
    int channel)
{
    (void)address; (void)expected; (void)phase; (void)channel;
    model_io_t *m = context;
    bool applied;
    const esp_err_t err = model_fault(m, &applied);
    if (err == ESP_OK) *value = m->reg;
    else if (applied) *value = (uint8_t)model_rand(m);   /* garbage left in the buffer */
    return err;
}
static void test_reported_state_matches_device_under_random_faults(void)
{
    unsigned lies = 0U, checks = 0U;
    for (uint32_t run = 0U; run < 2000U; ++run) {
        model_io_t m = {.reg = 0U, .seed = run * 2654435761U + 1U, .fault_pct = 20U};
        tca9548a_mux_t mux;
        const tca9548a_mux_io_t io = {.write_control = model_write, .read_control = model_read, .context = &m, .address = 0x70U};
        assert(tca9548a_mux_init(&mux, &io) == ESP_OK);
        for (unsigned op = 0U; op < 40U; ++op) {
            const uint8_t ch = (uint8_t)(model_rand(&m) % 8U);
            const bool do_select = (model_rand(&m) % 3U) != 0U;
            const esp_err_t err = do_select ? tca9548a_mux_select(&mux, ch) : tca9548a_mux_close(&mux);
            const tca9548a_mux_state_t state = tca9548a_mux_get_state(&mux);
            bool lie = false;
            if (do_select && err == ESP_OK && m.reg != (uint8_t)(1U << ch)) lie = true;
            if (!do_select && err == ESP_OK && m.reg != 0U) lie = true;
            if (state == TCA9548A_MUX_STATE_CLOSED && m.reg != 0U) lie = true;
            if (state == TCA9548A_MUX_STATE_SELECTED &&
                m.reg != 0U && m.reg != (uint8_t)(1U << tca9548a_mux_get_selected_channel(&mux))) lie = true;
            ++checks;
            if (lie) {
                if (lies == 0U) printf("mux lie: run=%u op=%u %s(%u) err=%d state=%d selected=%d device=0x%02x\n",
                    (unsigned)run, op, do_select ? "select" : "close", ch, (int)err, (int)state,
                    tca9548a_mux_get_selected_channel(&mux), m.reg);
                ++lies;
            }
        }
    }
    printf("mux model: checks=%u lies=%u\n", checks, lies);
    fflush(stdout);
    assert(lies == 0U);
}

int main(void)
{
    test_reset_requires_closed_readback();
    test_i2c_bus_adapter_uses_control_byte_without_register_address();
    test_select_closes_then_opens_one_channel();
    test_invalid_channel_does_not_touch_bus();
    test_selection_write_failure_recovers_closed();
    test_selection_readback_mismatch_recovers_closed();
    test_failed_recovery_leaves_fault();
    test_close_first_verify_timeout_retry_ok_returns_ok();
    test_close_both_verifies_fail_latches_fault();
    test_close_wrong_readback_latches_fault();
    test_successful_close_auto_clears_prior_mux_fault();
    test_reported_state_matches_device_under_random_faults();
    return 0;
}
