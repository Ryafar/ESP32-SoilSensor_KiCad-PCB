#include "rgb_test_task.h"

#include <stdbool.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "rgb_test";

#define COLOR_HOLD_MS 1000
/* Polled rather than interrupt-driven: a human press lasts 100 ms or more, and
 * the board's 10k/100 nF already filters bounce, so 20 ms polling misses
 * nothing and needs no ISR. */
#define BUTTON_POLL_MS 20

static const struct {
    const char *name;
    uint8_t r, g, b;
} k_cycle[] = {
    {"red", 255, 0, 0},
    {"green", 0, 255, 0},
    {"blue", 0, 0, 255},
    {"off", 0, 0, 0},
};

#define CYCLE_LEN (sizeof(k_cycle) / sizeof(k_cycle[0]))

static void toggle_power(const rgb_test_config_t *cfg, bool *powered)
{
    const esp_err_t err = *powered ? rgb_deinit() : rgb_init(cfg->rgb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "switching LED power failed: %s", esp_err_to_name(err));
        return;
    }
    *powered = !*powered;
    ESP_LOGI(TAG, "K2 pressed - LED supply %s", *powered
                      ? "ON, colour cycle resumes"
                      : "OFF (FET open, data low) - LED must be fully dark");
}

void rgb_test_task(void *arg)
{
    const rgb_test_config_t *cfg = arg;

    /* The board has the pull-up; the internal one stays off so the pin reads
     * what the button and R3 say and nothing else. */
    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << cfg->button_gpio,
        .mode = GPIO_MODE_INPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&button));

    ESP_LOGI(TAG, "colour cycle running - press K2 (GPIO%d) to switch the LED "
                  "supply off and on", cfg->button_gpio);

    bool powered = true;
    bool was_pressed = false;
    size_t step = 0;
    TickType_t next_color = xTaskGetTickCount();

    while (1) {
        const bool pressed = gpio_get_level(cfg->button_gpio) == 0;
        if (pressed && !was_pressed) {
            toggle_power(cfg, &powered);
            /* Restart the cycle at red so the first colour after power-up is
             * the one the log names. */
            step = 0;
            next_color = xTaskGetTickCount();
        }
        was_pressed = pressed;

        if (powered && xTaskGetTickCount() >= next_color) {
            ESP_LOGI(TAG, "LED should be %s", k_cycle[step].name);
            const esp_err_t err = rgb_set(k_cycle[step].r, k_cycle[step].g, k_cycle[step].b);
            if (err != ESP_OK) {
                /* No abort: a task that dies on a failed LED write takes the
                 * whole test session with it. */
                ESP_LOGE(TAG, "rgb_set failed: %s", esp_err_to_name(err));
            }
            step = (step + 1) % CYCLE_LEN;
            next_color = xTaskGetTickCount() + pdMS_TO_TICKS(COLOR_HOLD_MS);
        }

        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
    }
}
