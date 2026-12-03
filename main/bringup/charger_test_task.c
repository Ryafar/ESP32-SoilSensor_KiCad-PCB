#include "charger_test_task.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "bq25186.h"

static const char *TAG = "charger_test";

#define STATUS_POLL_MS 10000
#define PROBE_RETRY_MS 2000

static TaskHandle_t s_task;
static volatile uint32_t s_int_pulses;

/* /INT is a 128 us pulse - far too short to see by polling the pin, so the
 * edge is the only evidence it happened. The ISR counts and wakes the task;
 * the I2C read that explains the pulse happens in task context. */
static void IRAM_ATTR int_isr(void *arg)
{
    (void)arg;
    s_int_pulses++;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static void setup_pins(const charger_test_config_t *cfg)
{
    /* All three nets have board resistors (10k up on INT and PG, 10k down on
     * /CE), so the internal pulls stay off: an internal pull-up on /CE would
     * fight the pull-down and make the reading meaningless. */
    const gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << cfg->power_good_gpio) | (1ULL << cfg->ce_gpio),
        .mode = GPIO_MODE_INPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&inputs));

    const gpio_config_t int_pin = {
        .pin_bit_mask = 1ULL << cfg->int_gpio,
        .mode = GPIO_MODE_INPUT,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&int_pin));

    /* Tolerate an already-installed service: another bring-up task may have
     * got there first. */
    const esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }
    ESP_ERROR_CHECK(gpio_isr_handler_add(cfg->int_gpio, int_isr, NULL));
}

static void log_status(const charger_test_config_t *cfg, const char *why)
{
    bq25186_status_t status;
    if (bq25186_read_status(&status) != ESP_OK) {
        ESP_LOGW(TAG, "%s: status read failed, charger stopped responding", why);
        return;
    }

    /* Decoded per docs/hardware/hardware-info.md §4.4, raw bytes kept next to
     * it so a wrong decode can be spotted. */
    const unsigned chg_stat = (status.stat0 >> 5) & 0x3;
    static const char *const k_chg[] = {"not charging", "constant current",
                                        "constant voltage", "done or disabled"};
    ESP_LOGI(TAG, "%s: STAT0=0x%02X STAT1=0x%02X FLAG0=0x%02X | %s, VIN %s%s%s%s | "
                  "pins: /CE=%d PG=%d INT=%d | pulses so far %lu",
             why, status.stat0, status.stat1, status.flag0, k_chg[chg_stat],
             (status.stat0 & 0x01) ? "good" : "absent",
             (status.stat1 & 0x40) ? ", BUVLO (no cell?)" : "",
             (status.stat1 & 0x02) ? ", K3 WAKE1 (short press)" : "",
             (status.stat1 & 0x01) ? ", K3 WAKE2 (long press)" : "",
             gpio_get_level(cfg->ce_gpio), gpio_get_level(cfg->power_good_gpio),
             gpio_get_level(cfg->int_gpio), (unsigned long)s_int_pulses);
}

void charger_test_task(void *arg)
{
    const charger_test_config_t *cfg = arg;
    s_task = xTaskGetCurrentTaskHandle();

    /* Retry rather than give up: on a bench the charger may only answer once
     * USB is plugged in, and a task that already exited cannot tell you that. */
    while (bq25186_probe() != ESP_OK) {
        ESP_LOGE(TAG, "no ACK at 0x%02X - check SDA/SCL wiring, pull-ups, and "
                      "whether the chip has power", BQ25186_I2C_ADDR_DEFAULT);
        vTaskDelay(pdMS_TO_TICKS(PROBE_RETRY_MS));
    }

    ESP_LOGI(TAG, "register dump - compare against hardware-info.md §4.1a");
    const esp_err_t err = bq25186_dump_registers();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "dump failed: %s", esp_err_to_name(err));
    }

    uint16_t ichg_ma = 0;
    if (bq25186_get_charge_current(&ichg_ma) == ESP_OK) {
        ESP_LOGI(TAG, "charge current currently set to %u mA%s", ichg_ma,
                 ichg_ma == 10 ? " (reset default, charger unconfigured)" : "");
    }

    /* After the dump, so the first FLAG0 read above has already consumed
     * whatever latched during boot and every pulse from here on is fresh. */
    setup_pins(cfg);
    ESP_LOGI(TAG, "listening for /INT on GPIO%d - plug/unplug USB or press K3",
             cfg->int_gpio);

    while (1) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(STATUS_POLL_MS)) > 0) {
            log_status(cfg, "/INT pulse");
        } else {
            log_status(cfg, "poll");
        }
    }
}
