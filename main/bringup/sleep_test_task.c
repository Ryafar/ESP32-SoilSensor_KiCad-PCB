#include "sleep_test_task.h"

#include <inttypes.h>
#include <stdbool.h>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "config.h"
#include "rgb.h"

/* How the sleep test wakes on the charger's /INT pin during deep sleep.
 *   1 = the LP core watches the pin and wakes the main CPU. Catches the
 *       unstretched 128 us pulse, no rework needed.
 *   0 = EXT1 wake-up. Needs the pulse stretched by the 100 nF rework. */
#define SLEEP_TEST_USE_LP_CORE 1

#if SLEEP_TEST_USE_LP_CORE
#include "driver/rtc_io.h"
#include "hal/rtc_io_ll.h"
#include "ulp_lp_core.h"
#endif

static const char *TAG = "sleep_test";

#define SLEEP_TIME_US     (10ULL * 1000000ULL)
#define SLEEP_TIME_S      (SLEEP_TIME_US / 1000000ULL)
#define AWAKE_TIME_MS     3000
#define HEARTBEAT_MS      1000
#define WAKE_COLOR_MS     1000
#define BUTTON_POLL_MS    20
#define RELEASE_POLL_MS   100

/* Tells a wake from this test apart from any other deep-sleep reset. */
#define SLEEP_TEST_MAGIC  0x534C5054U

static RTC_DATA_ATTR uint32_t s_deep_sleep_magic;

#if SLEEP_TEST_USE_LP_CORE

extern const uint8_t ulp_sleep_bin_start[] asm("_binary_ulp_sleep_bin_start");
extern const uint8_t ulp_sleep_bin_end[] asm("_binary_ulp_sleep_bin_end");

static void arm_int_wakeup(void)
{
    ESP_ERROR_CHECK(ulp_lp_core_load_binary(ulp_sleep_bin_start,
                                           ulp_sleep_bin_end - ulp_sleep_bin_start));
    ESP_ERROR_CHECK(rtc_gpio_init(PIN_CHARGER_INT));
    ESP_ERROR_CHECK(rtc_gpio_set_direction(PIN_CHARGER_INT, RTC_GPIO_MODE_INPUT_ONLY));
    ESP_ERROR_CHECK(rtc_gpio_pulldown_dis(PIN_CHARGER_INT));
    ESP_ERROR_CHECK(rtc_gpio_pullup_dis(PIN_CHARGER_INT));
    /* A stale edge would wake the LP core the moment it starts. */
    rtcio_ll_clear_interrupt_status();
    ESP_ERROR_CHECK(rtc_gpio_wakeup_enable(PIN_CHARGER_INT, GPIO_INTR_NEGEDGE));
    ESP_ERROR_CHECK(esp_sleep_enable_ulp_wakeup());

    ulp_lp_core_cfg_t cfg = {
        .wakeup_source = ULP_LP_CORE_WAKEUP_SOURCE_LP_IO,
    };
    ESP_ERROR_CHECK(ulp_lp_core_run(&cfg));
}

/* The LP core keeps running across the wake; stop it and give the pin back to
 * the digital GPIO matrix. */
static void release_int_wakeup(void)
{
    ulp_lp_core_stop();
    ESP_ERROR_CHECK(rtc_gpio_wakeup_disable(PIN_CHARGER_INT));
    rtcio_ll_clear_interrupt_status();
    ESP_ERROR_CHECK(rtc_gpio_deinit(PIN_CHARGER_INT));
}

#else

static void arm_int_wakeup(void)
{
    ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup_io(1ULL << PIN_CHARGER_INT,
                                                   ESP_EXT1_WAKEUP_ANY_LOW));
}

static void release_int_wakeup(void)
{
}

#endif

static void log_heartbeat(TickType_t *last, const char *state)
{
    const TickType_t now = xTaskGetTickCount();
    if (now - *last >= pdMS_TO_TICKS(HEARTBEAT_MS)) {
        ESP_LOGI(TAG, "awake (%s): /INT=%d K2=%d", state,
                 gpio_get_level(PIN_CHARGER_INT), gpio_get_level(PIN_USER_BUTTON));
        *last = now;
    }
}

/* Logs why the chip restarted and returns true if /INT woke it. Any wake that
 * is not the timer counts: without the 100 nF rework the wake can carry no
 * cause bit at all. */
static bool woke_on_int(esp_reset_reason_t reset_reason)
{
    const bool ours = reset_reason == ESP_RST_DEEPSLEEP &&
                      s_deep_sleep_magic == SLEEP_TEST_MAGIC;
    ESP_LOGI(TAG, "start: reset reason=%d, test marker=%s, /INT wake via %s",
             (int)reset_reason, ours ? "present" : "absent",
             SLEEP_TEST_USE_LP_CORE ? "LP core" : "EXT1");
    s_deep_sleep_magic = 0;
    if (!ours) {
        return false;
    }

    const uint32_t causes = esp_sleep_get_wakeup_causes();
    const bool timer = (causes & (1U << ESP_SLEEP_WAKEUP_TIMER)) != 0;
    const bool lp_core = (causes & (1U << ESP_SLEEP_WAKEUP_ULP)) != 0;
    const bool by_int = lp_core || !timer;
    ESP_LOGI(TAG, "deep sleep wake: causes=0x%" PRIx32 ", timer=%s, LP core=%s, "
                  "EXT1 pins=0x%" PRIx64 " -> %s",
             causes, timer ? "yes" : "no", lp_core ? "yes" : "no",
             esp_sleep_get_ext1_wakeup_status(), by_int ? "/INT" : "timer");
    return by_int;
}

/* Keeps the device awake for AWAKE_TIME_MS. Returns true if K2 was pressed
 * (after having been released), which stops the test. */
static bool awake_phase(TickType_t *last_heartbeat, bool int_wake)
{
    bool k2_released = gpio_get_level(PIN_USER_BUTTON) != 0;
    bool wake_color_shown = int_wake;
    const TickType_t start = xTaskGetTickCount();

    while (xTaskGetTickCount() - start < pdMS_TO_TICKS(AWAKE_TIME_MS)) {
        if (wake_color_shown && xTaskGetTickCount() - start >= pdMS_TO_TICKS(WAKE_COLOR_MS)) {
            ESP_ERROR_CHECK(rgb_set(0, 255, 0));
            wake_color_shown = false;
        }
        log_heartbeat(last_heartbeat, "sleep test");

        if (gpio_get_level(PIN_USER_BUTTON) != 0) {
            k2_released = true;
        } else if (k2_released) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
    }
    return false;
}

/* A low /INT would wake the device again immediately. */
static void wait_for_int_release(TickType_t *last_heartbeat)
{
    if (gpio_get_level(PIN_CHARGER_INT) != 0) {
        return;
    }
    ESP_LOGW(TAG, "waiting for /INT to release before sleeping");
    while (gpio_get_level(PIN_CHARGER_INT) == 0) {
        log_heartbeat(last_heartbeat, "waiting for /INT release");
        vTaskDelay(pdMS_TO_TICKS(RELEASE_POLL_MS));
    }
    ESP_LOGI(TAG, "/INT released");
}

static void stay_awake_for_flashing(TickType_t *last_heartbeat)
{
    ESP_ERROR_CHECK(rgb_set(255, 255, 255));
    ESP_LOGI(TAG, "sleep test stopped; ready to flash (reset to restart test)");
    while (1) {
        log_heartbeat(last_heartbeat, "ready to flash");
        vTaskDelay(pdMS_TO_TICKS(RELEASE_POLL_MS));
    }
}

static void enter_deep_sleep(void)
{
    ESP_LOGI(TAG, "preparing deep sleep: /INT=%d K2=%d, timer=%llu s, LED off",
             gpio_get_level(PIN_CHARGER_INT), gpio_get_level(PIN_USER_BUTTON), SLEEP_TIME_S);
    ESP_ERROR_CHECK(rgb_deinit());
    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(SLEEP_TIME_US));
    arm_int_wakeup();
    s_deep_sleep_magic = SLEEP_TEST_MAGIC;
    ESP_LOGI(TAG, "entering deep sleep; the device restarts on wake");
    esp_deep_sleep_start();
}

void sleep_test_task(void *arg)
{
    const rgb_config_t *rgb_cfg = arg;
    const bool int_wake = woke_on_int(esp_reset_reason());

    release_int_wakeup();
    const gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << PIN_CHARGER_INT) | (1ULL << PIN_USER_BUTTON),
        .mode = GPIO_MODE_INPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&inputs));
    ESP_LOGI(TAG, "input levels: /INT=%d K2=%d (0 = active)",
             gpio_get_level(PIN_CHARGER_INT), gpio_get_level(PIN_USER_BUTTON));

    ESP_ERROR_CHECK(rgb_init(rgb_cfg));
    if (int_wake) {
        ESP_ERROR_CHECK(rgb_set(255, 0, 0));
        ESP_LOGI(TAG, "red for 1 s: woken by /INT (K3 or another charger event)");
    } else {
        ESP_ERROR_CHECK(rgb_set(0, 255, 0));
    }
    ESP_LOGI(TAG, "deep sleep follows in %d s; wake: charger /INT or %llu s timer",
             AWAKE_TIME_MS / 1000, SLEEP_TIME_S);
    ESP_LOGI(TAG, "press K2 within %d s to stop the test and stay awake for flashing",
             AWAKE_TIME_MS / 1000);

    TickType_t last_heartbeat = xTaskGetTickCount();
    if (awake_phase(&last_heartbeat, int_wake)) {
        stay_awake_for_flashing(&last_heartbeat);
    }
    wait_for_int_release(&last_heartbeat);
    enter_deep_sleep();
}
