#include "aht20_test_task.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "aht20_test";

/* Commands and status bits from the AHT20 datasheet (Aosong, v1.1). */
#define AHT20_CMD_INIT        0xBE
#define AHT20_CMD_TRIGGER     0xAC
#define AHT20_STATUS_BUSY     0x80
#define AHT20_STATUS_CAL      0x08

/* The datasheet asks for 40 ms after power-up, 10 ms after init and 80 ms
 * after a trigger. All are rounded up to whole 10 ms ticks plus one, because
 * pdMS_TO_TICKS truncates and a delay that lands short of the conversion just
 * reads the busy flag. */
#define AHT20_POWERUP_MS      40
#define AHT20_INIT_MS         20
#define AHT20_MEASURE_MS      80
#define AHT20_BUSY_RETRIES    5
#define AHT20_RETRY_MS        20

#define I2C_TIMEOUT_MS 100
#define POLL_MS        2000

static i2c_master_dev_handle_t s_dev;

static void wait_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms) + 1);
}

/* The AHT20 answers any read with its status byte first, so a one-byte read
 * is the status - no command needed. */
static esp_err_t read_status(uint8_t *status)
{
    return i2c_master_receive(s_dev, status, 1, I2C_TIMEOUT_MS);
}

/* CRC-8, polynomial 0x31, init 0xFF, over status + 5 data bytes. */
static uint8_t crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

/* "-1.05" style from hundredths, without dragging float formatting into the
 * log path. */
static void fmt_centi(char *buf, size_t len, int32_t centi)
{
    snprintf(buf, len, "%s%ld.%02ld", centi < 0 ? "-" : "",
             (long)(labs(centi) / 100), (long)(labs(centi) % 100));
}

static esp_err_t ensure_calibrated(void)
{
    uint8_t status = 0;
    ESP_RETURN_ON_ERROR(read_status(&status), TAG, "status read");
    ESP_LOGI(TAG, "status 0x%02X: %s, %s", status,
             (status & AHT20_STATUS_CAL) ? "calibrated" : "NOT calibrated",
             (status & AHT20_STATUS_BUSY) ? "busy" : "idle");
    if (status & AHT20_STATUS_CAL) {
        return ESP_OK;
    }

    ESP_LOGW(TAG, "sending the init command (0xBE 0x08 0x00)");
    const uint8_t init[] = {AHT20_CMD_INIT, 0x08, 0x00};
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_dev, init, sizeof(init), I2C_TIMEOUT_MS),
                        TAG, "init command");
    wait_ms(AHT20_INIT_MS);
    ESP_RETURN_ON_ERROR(read_status(&status), TAG, "status read after init");
    ESP_RETURN_ON_FALSE(status & AHT20_STATUS_CAL, ESP_FAIL, TAG,
                        "still not calibrated after init (status 0x%02X) - bad part?", status);
    ESP_LOGI(TAG, "calibrated after init");
    return ESP_OK;
}

/* One measurement. Temperature in 1/100 degC, humidity in 1/100 %RH. */
static esp_err_t measure(int32_t *temp_centi, int32_t *rh_centi, bool *crc_ok)
{
    const uint8_t trigger[] = {AHT20_CMD_TRIGGER, 0x33, 0x00};
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_dev, trigger, sizeof(trigger), I2C_TIMEOUT_MS),
                        TAG, "trigger");
    wait_ms(AHT20_MEASURE_MS);

    uint8_t buf[7];
    for (int attempt = 0;; attempt++) {
        ESP_RETURN_ON_ERROR(i2c_master_receive(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS),
                            TAG, "read result");
        if (!(buf[0] & AHT20_STATUS_BUSY)) {
            break;
        }
        ESP_RETURN_ON_FALSE(attempt < AHT20_BUSY_RETRIES, ESP_ERR_TIMEOUT, TAG,
                            "still busy after %d retries", AHT20_BUSY_RETRIES);
        wait_ms(AHT20_RETRY_MS);
    }

    *crc_ok = crc8(buf, 6) == buf[6];

    /* 20 bits each, humidity first, sharing the middle byte. */
    const uint32_t raw_rh = ((uint32_t)buf[1] << 12) | ((uint32_t)buf[2] << 4) | (buf[3] >> 4);
    const uint32_t raw_t = (((uint32_t)buf[3] & 0x0F) << 16) | ((uint32_t)buf[4] << 8) | buf[5];

    /* RH = raw / 2^20 * 100 %, T = raw / 2^20 * 200 - 50 degC. */
    *rh_centi = (int32_t)(((uint64_t)raw_rh * 10000) >> 20);
    *temp_centi = (int32_t)(((uint64_t)raw_t * 20000) >> 20) - 5000;
    return ESP_OK;
}

void aht20_test_task(void *arg)
{
    const aht20_test_config_t *cfg = arg;

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = cfg->address,
        .scl_speed_hz = cfg->scl_speed_hz,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(cfg->bus, &dev_cfg, &s_dev));

    wait_ms(AHT20_POWERUP_MS);
    if (ensure_calibrated() != ESP_OK) {
        ESP_LOGE(TAG, "giving up - check that 0x%02X still ACKs in the I2C scan",
                 cfg->address);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "reading every %d s - breathe on the sensor (right of USB-C) "
                  "and RH must jump", POLL_MS / 1000);

    unsigned crc_failures = 0;
    while (1) {
        int32_t t = 0, rh = 0;
        bool crc_ok = false;
        const esp_err_t err = measure(&t, &rh, &crc_ok);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "measurement failed: %s", esp_err_to_name(err));
        } else {
            char t_str[12], rh_str[12];
            fmt_centi(t_str, sizeof(t_str), t);
            fmt_centi(rh_str, sizeof(rh_str), rh);
            if (!crc_ok) {
                crc_failures++;
            }
            ESP_LOGI(TAG, "air %s degC, %s %%RH  (CRC %s, %u failures so far)", t_str,
                     rh_str, crc_ok ? "ok" : "BAD", crc_failures);
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}
