#include "aht20_test_task.h"

#include <stdio.h>
#include <stdlib.h>

#include "aht20.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "aht20_test";

#define I2C_TIMEOUT_MS 100
#define POLL_MS        2000

/* "-1.05" style from hundredths, without dragging float formatting into the
 * log path. */
static void fmt_centi(char *buf, size_t len, int32_t centi)
{
    snprintf(buf, len, "%s%ld.%02ld", centi < 0 ? "-" : "",
             (long)(labs(centi) / 100), (long)(labs(centi) % 100));
}

void aht20_test_task(void *arg)
{
    const aht20_test_config_t *cfg = arg;

    const aht20_config_t drv_cfg = {
        .bus = cfg->bus,
        .device_address = cfg->address,
        .scl_speed_hz = cfg->scl_speed_hz,
        .timeout_ms = I2C_TIMEOUT_MS,
    };
    const esp_err_t init_err = aht20_init(&drv_cfg);
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "aht20_init failed: %s", esp_err_to_name(init_err));
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "driver build: reading every %d s - breathe on the sensor (right of "
                  "USB-C) and RH must jump", POLL_MS / 1000);

    unsigned ok = 0, crc_failures = 0, other_failures = 0;
    while (1) {
        aht20_reading_t r;
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t err = aht20_read(&r);
        const int took_ms = (int)((esp_timer_get_time() - t0) / 1000);

        if (err == ESP_OK) {
            ok++;
            char t_str[12], rh_str[12];
            fmt_centi(t_str, sizeof(t_str), r.temperature_centi_c);
            fmt_centi(rh_str, sizeof(rh_str), r.humidity_centi_pct);
            ESP_LOGI(TAG, "air %s degC, %s %%RH  (read took %d ms | ok %u, CRC bad %u, "
                          "other errors %u)",
                     t_str, rh_str, took_ms, ok, crc_failures, other_failures);
        } else {
            if (err == ESP_ERR_INVALID_CRC) {
                crc_failures++;
            } else {
                other_failures++;
            }
            ESP_LOGE(TAG, "aht20_read failed: %s after %d ms (ok %u, CRC bad %u, "
                          "other errors %u)",
                     esp_err_to_name(err), took_ms, ok, crc_failures, other_failures);
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}
