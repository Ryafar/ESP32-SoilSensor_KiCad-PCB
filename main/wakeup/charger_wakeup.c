#include "charger_wakeup.h"

#include "config.h"
#include "esp_sleep.h"

#if CHARGER_INT_USE_LP_CORE
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_check.h"
#include "hal/rtc_io_ll.h"
#include "ulp_lp_core.h"

static const char *TAG = "charger_wakeup";

extern const uint8_t ulp_sleep_bin_start[] asm("_binary_ulp_sleep_bin_start");
extern const uint8_t ulp_sleep_bin_end[] asm("_binary_ulp_sleep_bin_end");

esp_err_t charger_wakeup_release(void)
{
    ulp_lp_core_stop();
    ESP_RETURN_ON_ERROR(rtc_gpio_wakeup_disable(PIN_CHARGER_INT), TAG,
                        "disable /INT wake failed");
    rtcio_ll_clear_interrupt_status();
    return rtc_gpio_deinit(PIN_CHARGER_INT);
}

esp_err_t charger_wakeup_arm(void)
{
    esp_err_t ret;
    ESP_GOTO_ON_ERROR(ulp_lp_core_load_binary(ulp_sleep_bin_start,
                                              ulp_sleep_bin_end - ulp_sleep_bin_start),
                      fail, TAG, "load LP program failed");
    ESP_GOTO_ON_ERROR(rtc_gpio_init(PIN_CHARGER_INT), fail, TAG, "init /INT failed");
    ESP_GOTO_ON_ERROR(rtc_gpio_set_direction(PIN_CHARGER_INT, RTC_GPIO_MODE_INPUT_ONLY),
                      fail, TAG, "set /INT direction failed");
    ESP_GOTO_ON_ERROR(rtc_gpio_pulldown_dis(PIN_CHARGER_INT), fail, TAG,
                      "disable /INT pulldown failed");
    ESP_GOTO_ON_ERROR(rtc_gpio_pullup_dis(PIN_CHARGER_INT), fail, TAG,
                      "disable /INT pullup failed");
    rtcio_ll_clear_interrupt_status();
    ESP_GOTO_ON_ERROR(rtc_gpio_wakeup_enable(PIN_CHARGER_INT, GPIO_INTR_NEGEDGE),
                      fail, TAG, "enable /INT edge failed");
    ulp_lp_core_cfg_t cfg = {
        .wakeup_source = ULP_LP_CORE_WAKEUP_SOURCE_LP_IO,
    };
    ESP_GOTO_ON_ERROR(esp_sleep_enable_ulp_wakeup(), fail, TAG, "enable LP wake failed");
    ret = ulp_lp_core_run(&cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "start LP core failed: %s", esp_err_to_name(ret));
        const esp_err_t disable_err = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ULP);
        if (disable_err != ESP_OK) {
            ESP_LOGE(TAG, "disable LP wake failed: %s", esp_err_to_name(disable_err));
        }
        goto fail;
    }
    return ESP_OK;

fail:;
    const esp_err_t cleanup_err = charger_wakeup_release();
    if (cleanup_err != ESP_OK) {
        ESP_LOGE(TAG, "release /INT after arm failure: %s", esp_err_to_name(cleanup_err));
    }
    return ret;
}

#else

esp_err_t charger_wakeup_arm(void)
{
    return esp_sleep_enable_ext1_wakeup_io(1ULL << PIN_CHARGER_INT,
                                           ESP_EXT1_WAKEUP_ANY_LOW);
}

esp_err_t charger_wakeup_release(void)
{
    return ESP_OK;
}

#endif
