#include "tmp112_test_task.h"

#include <stdio.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tmp112.h"

static const char *TAG = "tmp112_test";

#define I2C_TIMEOUT_MS 100
#define POLL_MS        2000

static void fmt_centi(char *buf, size_t len, int32_t centi)
{
    snprintf(buf, len, "%s%ld.%02ld", centi < 0 ? "-" : "",
             (long)(labs(centi) / 100), (long)(labs(centi) % 100));
}

void tmp112_test_task(void *arg)
{
    const tmp112_test_config_t *cfg = arg;

    const tmp112_config_t drv_cfg = {
        .bus = cfg->bus,
        .device_address = cfg->address,
        .scl_speed_hz = cfg->scl_speed_hz,
        .timeout_ms = I2C_TIMEOUT_MS,
    };
    const esp_err_t init_err = tmp112_init(&drv_cfg);
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "tmp112_init failed: %s - the four traces through the spike "
                      "(3V3, GND, SDA, SCL) are the first suspect",
                 esp_err_to_name(init_err));
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "driver build: shutdown + one-shot, reading every %d s - hold the "
                  "spike tip between two fingers and the value must climb",
             POLL_MS / 1000);

    unsigned ok = 0, failures = 0;
    while (1) {
        int32_t centi = 0;
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t err = tmp112_read(&centi);
        const int took_ms = (int)((esp_timer_get_time() - t0) / 1000);

        if (err == ESP_OK) {
            ok++;
            char t_str[12];
            fmt_centi(t_str, sizeof(t_str), centi);
            ESP_LOGI(TAG, "tip %s degC  (read took %d ms | ok %u, failed %u)", t_str,
                     took_ms, ok, failures);
        } else {
            failures++;
            ESP_LOGE(TAG, "tmp112_read failed: %s after %d ms (ok %u, failed %u)",
                     esp_err_to_name(err), took_ms, ok, failures);
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}
