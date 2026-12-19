#include "undervoltage_test_task.h"

#include "../app/app_sample.h"
#include "../app/app_screen.h"
#include "../app/app_settings.h"
#include "config.h"
#include "eink.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "uv_test";

/* app_screen.c reads the settings, which in the application come from NVS. The
 * low-battery screen does not use any of them, and the NVS loader is not part of
 * this build, so an all-zero set stands in. */
const app_settings_t *app_settings(void)
{
    static const app_settings_t settings;
    return &settings;
}

void undervoltage_test_task(void *arg)
{
    (void)arg;

    const eink_config_t config = {
        .spi_host = EPD_SPI_HOST,
        .pin_clk = PIN_EPD_CLK,
        .pin_mosi = PIN_EPD_MOSI,
        .pin_cs = PIN_EPD_CS,
        .pin_dc = PIN_EPD_DC,
        .pin_rst = PIN_EPD_RST,
        .pin_busy = PIN_EPD_BUSY,
        .pin_power = PIN_EPD_POWER,
        .power_active_low = EPD_POWER_ACTIVE_LOW,
    };

    esp_err_t err = eink_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "eink_init failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    /* 100 mV under the ship-mode threshold, no USB: the exact case in which the
     * application draws this screen and then opens the BATFET. */
    const app_sample_t sample = {
        .soil_percent = -1,
        .battery_mv = BATTERY_SHIP_MODE_MV - 100,
    };
    ESP_LOGI(TAG, "simulated undervoltage: %d mV (ship mode below %d mV) - the panel should "
                  "show the skull and \"BITTE AUFLADEN\"",
             sample.battery_mv, BATTERY_SHIP_MODE_MV);

    const int64_t started_us = esp_timer_get_time();
    app_screen_draw(&sample, true);
    err = eink_refresh(true);
    ESP_LOGI(TAG, "refresh: %s in %lld ms", esp_err_to_name(err),
             (esp_timer_get_time() - started_us) / 1000);

    const esp_err_t off_err = eink_power_off();
    if (off_err != ESP_OK) {
        ESP_LOGE(TAG, "eink_power_off failed: %s", esp_err_to_name(off_err));
    }

    vTaskDelete(NULL);
}
