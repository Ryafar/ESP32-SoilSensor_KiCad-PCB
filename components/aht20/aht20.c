#include "aht20.h"

#include <stdbool.h>

#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "aht20";

/* Commands and status bits from the AHT20 datasheet (Aosong, v1.1). */
#define CMD_INIT          0xBE
#define CMD_TRIGGER       0xAC
#define STATUS_BUSY       0x80
#define STATUS_CALIBRATED 0x08

/* The datasheet asks for 10 ms after init and 80 ms after a trigger. The
 * extra tick in wait_ms() covers pdMS_TO_TICKS truncating: a delay that lands
 * short of the conversion only reads the busy flag and costs a retry. */
#define INIT_MS        10
#define MEASURE_MS     80
#define BUSY_RETRIES   5
#define RETRY_MS       20

static i2c_master_dev_handle_t s_dev;
static int s_timeout_ms;

static void wait_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms) + 1);
}

/* The AHT20 answers any read with its status byte first, so a one-byte read
 * is the status - no command needed. Proven on rev 0.2.0 in bring-up. */
static esp_err_t read_status(uint8_t *status)
{
    return i2c_master_receive(s_dev, status, 1, s_timeout_ms);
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

/* Checked on every read rather than once at init: the bit lives in the part,
 * not in RAM, and a brown-out that resets the sensor but not the ESP32 would
 * otherwise go unnoticed until the values went wrong. It costs one byte. */
static esp_err_t ensure_calibrated(void)
{
    uint8_t status = 0;
    ESP_RETURN_ON_ERROR(read_status(&status), TAG, "status read");
    if (status & STATUS_CALIBRATED) {
        return ESP_OK;
    }

    ESP_LOGW(TAG, "status 0x%02X, not calibrated - sending init", status);
    const uint8_t init[] = {CMD_INIT, 0x08, 0x00};
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_dev, init, sizeof(init), s_timeout_ms),
                        TAG, "init command");
    wait_ms(INIT_MS);
    ESP_RETURN_ON_ERROR(read_status(&status), TAG, "status read after init");
    ESP_RETURN_ON_FALSE(status & STATUS_CALIBRATED, ESP_FAIL, TAG,
                        "still not calibrated after init (status 0x%02X)", status);
    return ESP_OK;
}

esp_err_t aht20_init(const aht20_config_t *config)
{
    ESP_RETURN_ON_FALSE(config != NULL, ESP_ERR_INVALID_ARG, TAG, "config is NULL");
    ESP_RETURN_ON_FALSE(config->bus != NULL, ESP_ERR_INVALID_ARG, TAG, "bus is NULL");
    ESP_RETURN_ON_FALSE(s_dev == NULL, ESP_ERR_INVALID_STATE, TAG, "already initialized");

    const i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = config->device_address,
        .scl_speed_hz = config->scl_speed_hz,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(config->bus, &dev_config, &s_dev),
                        TAG, "failed to add device at 0x%02X", config->device_address);
    s_timeout_ms = config->timeout_ms;
    return ESP_OK;
}

esp_err_t aht20_deinit(void)
{
    ESP_RETURN_ON_FALSE(s_dev != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");

    ESP_RETURN_ON_ERROR(i2c_master_bus_rm_device(s_dev), TAG, "failed to remove device");
    s_dev = NULL;
    return ESP_OK;
}

esp_err_t aht20_read(aht20_reading_t *out)
{
    ESP_RETURN_ON_FALSE(s_dev != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "out is NULL");

    ESP_RETURN_ON_ERROR(ensure_calibrated(), TAG, "calibration");

    const uint8_t trigger[] = {CMD_TRIGGER, 0x33, 0x00};
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_dev, trigger, sizeof(trigger), s_timeout_ms),
                        TAG, "trigger");
    wait_ms(MEASURE_MS);

    uint8_t buf[7];
    for (int attempt = 0;; attempt++) {
        ESP_RETURN_ON_ERROR(i2c_master_receive(s_dev, buf, sizeof(buf), s_timeout_ms),
                            TAG, "read result");
        if (!(buf[0] & STATUS_BUSY)) {
            break;
        }
        ESP_RETURN_ON_FALSE(attempt < BUSY_RETRIES, ESP_ERR_TIMEOUT, TAG,
                            "still busy after %d retries", BUSY_RETRIES);
        wait_ms(RETRY_MS);
    }

    ESP_RETURN_ON_FALSE(crc8(buf, 6) == buf[6], ESP_ERR_INVALID_CRC, TAG,
                        "CRC mismatch (got 0x%02X, computed 0x%02X)", buf[6], crc8(buf, 6));

    /* 20 bits each, humidity first, sharing the middle byte. */
    const uint32_t raw_rh = ((uint32_t)buf[1] << 12) | ((uint32_t)buf[2] << 4) | (buf[3] >> 4);
    const uint32_t raw_t = (((uint32_t)buf[3] & 0x0F) << 16) | ((uint32_t)buf[4] << 8) | buf[5];

    /* RH = raw / 2^20 * 100 %, T = raw / 2^20 * 200 - 50 degC. */
    out->humidity_centi_pct = (int32_t)(((uint64_t)raw_rh * 10000) >> 20);
    out->temperature_centi_c = (int32_t)(((uint64_t)raw_t * 20000) >> 20) - 5000;
    return ESP_OK;
}
