#include "tmp112_test_task.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "tmp112_test";

/* Register pointer values and configuration bits, TMP112 datasheet
 * (SBOS473), register-compatible with the TMP102. The configuration register
 * is 16 bits, sent MSB first; the bits named here are all in the first byte. */
#define TMP112_REG_TEMP        0x00
#define TMP112_REG_CONFIG      0x01
#define TMP112_CONFIG_RESET    0x60A0
#define TMP112_CFG1_SD         0x01 // shutdown
#define TMP112_CFG1_OS         0x80 // one-shot trigger / conversion done

/* A conversion takes 26 ms typical, 35 ms max. 40 ms is four ticks at
 * 100 Hz, so the wait is never cut short by tick rounding. */
#define TMP112_CONVERSION_MS   40

#define CONTINUOUS_READINGS 3
#define I2C_TIMEOUT_MS      100
#define POLL_MS             2000

static i2c_master_dev_handle_t s_dev;

static esp_err_t read_reg16(uint8_t reg, uint16_t *value)
{
    uint8_t buf[2];
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(s_dev, &reg, 1, buf, sizeof(buf),
                                                    I2C_TIMEOUT_MS),
                        TAG, "read reg 0x%02X", reg);
    *value = ((uint16_t)buf[0] << 8) | buf[1];
    return ESP_OK;
}

static esp_err_t write_config(uint16_t value)
{
    const uint8_t buf[] = {TMP112_REG_CONFIG, value >> 8, value & 0xFF};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS);
}

/* 12-bit two's complement, left-aligned in 16 bits, 0.0625 degC per LSB.
 * Returned in 1/100 degC so the log needs no float formatting. */
static esp_err_t read_temp_centi(int32_t *centi)
{
    uint16_t raw = 0;
    ESP_RETURN_ON_ERROR(read_reg16(TMP112_REG_TEMP, &raw), TAG, "temperature");
    const int32_t counts = (int16_t)raw >> 4; // arithmetic shift keeps the sign
    *centi = counts * 625 / 100;
    return ESP_OK;
}

static void fmt_centi(char *buf, size_t len, int32_t centi)
{
    snprintf(buf, len, "%s%ld.%02ld", centi < 0 ? "-" : "",
             (long)(labs(centi) / 100), (long)(labs(centi) % 100));
}

/* Starts a single conversion from shutdown, waits it out, reads the result.
 * The OS bit is read back too: it reads 0 while converting, so a 0 after the
 * full conversion time means the trigger never took effect. */
static esp_err_t one_shot(uint16_t config_sd, int32_t *centi, bool *os_done)
{
    ESP_RETURN_ON_ERROR(write_config(config_sd | (TMP112_CFG1_OS << 8)), TAG, "trigger");
    vTaskDelay(pdMS_TO_TICKS(TMP112_CONVERSION_MS));

    uint16_t config = 0;
    ESP_RETURN_ON_ERROR(read_reg16(TMP112_REG_CONFIG, &config), TAG, "config after trigger");
    *os_done = (config >> 8) & TMP112_CFG1_OS;
    return read_temp_centi(centi);
}

void tmp112_test_task(void *arg)
{
    const tmp112_test_config_t *cfg = arg;

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = cfg->address,
        .scl_speed_hz = cfg->scl_speed_hz,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(cfg->bus, &dev_cfg, &s_dev));

    /* --- Question 1: identity and default mode --------------------------- */
    uint16_t config = 0;
    if (read_reg16(TMP112_REG_CONFIG, &config) != ESP_OK) {
        ESP_LOGE(TAG, "no answer at 0x%02X - the four traces through the spike "
                      "(3V3, GND, SDA, SCL) are the first suspect", cfg->address);
        vTaskDelete(NULL);
        return;
    }
    if (config == TMP112_CONFIG_RESET) {
        ESP_LOGI(TAG, "config 0x%04X - TMP112 reset value, 12-bit, 4 Hz continuous", config);
    } else {
        ESP_LOGW(TAG, "config 0x%04X, expected 0x%04X - another part, or it was "
                      "written since power-up", config, TMP112_CONFIG_RESET);
    }

    char t_str[12];
    int32_t centi = 0;
    for (int i = 0; i < CONTINUOUS_READINGS; i++) {
        /* 4 Hz conversion rate: anything slower than 250 ms between reads
         * sees a fresh value every time. */
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        if (read_temp_centi(&centi) == ESP_OK) {
            fmt_centi(t_str, sizeof(t_str), centi);
            ESP_LOGI(TAG, "continuous: tip %s degC", t_str);
        }
    }

    /* --- Question 2: shutdown + one-shot, the application's mode ---------- */
    const uint16_t config_sd = config | (TMP112_CFG1_SD << 8);
    if (write_config(config_sd) != ESP_OK) {
        ESP_LOGE(TAG, "could not enter shutdown - staying in continuous mode");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "shutdown mode, one conversion per reading from now on - hold the "
                  "spike tip between two fingers and the value must climb");

    while (1) {
        bool os_done = false;
        const esp_err_t err = one_shot(config_sd, &centi, &os_done);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "one-shot failed: %s", esp_err_to_name(err));
        } else {
            fmt_centi(t_str, sizeof(t_str), centi);
            ESP_LOGI(TAG, "one-shot:   tip %s degC  (OS bit %d after %d ms%s)", t_str,
                     os_done, TMP112_CONVERSION_MS,
                     os_done ? "" : " - conversion did not finish or never started");
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}
