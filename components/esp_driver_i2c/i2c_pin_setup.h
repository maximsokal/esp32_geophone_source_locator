#pragma once

/* Internal helper. Leave the line released before switching to open drain.
 * The caller must not route the peripheral to a partially configured pin. */
static inline esp_err_t i2c_setup_open_drain_pin(gpio_num_t pin, bool pullup)
{
    esp_err_t err = gpio_set_level(pin, 1);
    if (err != ESP_OK) return err;
    err = gpio_input_enable(pin);
    if (err != ESP_OK) return err;
    err = gpio_od_enable(pin);
    if (err != ESP_OK) return err;
    err = pullup ? gpio_pullup_en(pin) : gpio_pullup_dis(pin);
    if (err != ESP_OK) return err;
    err = gpio_pulldown_dis(pin);
    if (err != ESP_OK) return err;
    return gpio_func_sel(pin, PIN_FUNC_GPIO);
}
