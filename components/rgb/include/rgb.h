/* Status LED driver for a single WS2812-compatible LED (SK6812MINI-HS on
 * rev 0.2.0, Wuerth WL-ICLED on rev 0.1.0).
 *
 * Bit timing is handled by espressif/led_strip on the RMT peripheral. This
 * component adds the board-level status semantics on top, and optionally a
 * load switch in the LED's supply.
 *
 * The driver is board-agnostic: the GPIOs come in through rgb_init(), the
 * board's pin map lives in main/config.h.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Status colors. The mapping to RGB values lives in rgb.c so that callers talk
 * about device state, not about color. */
typedef enum {
    RGB_STATUS_OFF = 0,
    RGB_STATUS_BOOT,        // white, board came up
    RGB_STATUS_MEASURING,   // blue, sampling soil or battery
    RGB_STATUS_CHARGING,    // yellow, charger reports charge in progress
    RGB_STATUS_BATTERY_LOW, // red, below the ship-mode threshold
    RGB_STATUS_FAULT,       // magenta, charger fault or failed measurement
} rgb_status_t;

typedef struct {
    int gpio_num;       // data-in pin of the LED
    uint8_t brightness; // 0-255, scales every color; the LED is bright, 16 is plenty

    /* Load switch in the LED's supply, or -1 if the LED is always powered.
     * rgb_init() switches it on, rgb_deinit() switches it off. */
    int power_gpio;
    bool power_active_low;
} rgb_config_t;

/* Powers the LED (if switched) and claims one RMT TX channel. The LED is dark
 * when this returns. */
esp_err_t rgb_init(const rgb_config_t *config);

/* Releases the RMT channel, drives the data line low and switches the supply
 * off - in that order, because a data line left high back-feeds an unpowered
 * LED through its input. Call before deep sleep. */
esp_err_t rgb_deinit(void);

/* Raw color, before brightness scaling. */
esp_err_t rgb_set(uint8_t red, uint8_t green, uint8_t blue);

esp_err_t rgb_set_status(rgb_status_t status);

esp_err_t rgb_off(void);

/* Blocking blink, meant for bring-up and brief status feedback. */
esp_err_t rgb_blink(rgb_status_t status, uint32_t on_ms, uint32_t off_ms, uint32_t times);

#ifdef __cplusplus
}
#endif
