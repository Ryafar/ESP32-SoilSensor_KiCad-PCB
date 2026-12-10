#include "tmp112.h"

#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "tmp112";

/* Register pointers and configuration bits, TMP112 datasheet (SBOS473). The
 * configuration register is 16 bits, MSB first; both bits used here sit in
 * the first byte. */
#define REG_TEMP        0x00
#define REG_CONFIG      0x01
#define CONFIG_RESET    0x60A0 // 12-bit, 4 Hz continuous, comparator mode
#define CONFIG_SD       0x0100 // shutdown
#define CONFIG_OS       0x8000 // write: start one conversion; read: 1 = done

/* 26 ms typical, 35 ms max. 40 ms is four whole ticks at 100 Hz, so tick
 * rounding never cuts the wait short; the OS poll below catches the rest. */
#define CONVERSION_MS   40
#define POLL_RETRIES    3
#define POLL_MS         10

static i2c_master_dev_handle_t s_dev;
static int s_timeout_ms;
static uint16_t s_config_sd; // the part's own configuration, with SD set

static esp_err_t read_reg16(uint8_t reg, uint16_t *value)
{
    uint8_t buf[2];
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(s_dev, &reg, 1, buf, sizeof(buf),
                                                    s_timeout_ms),
                        TAG, "read reg 0x%02X", reg);
    *value = ((uint16_t)buf[0] << 8) | buf[1];
    return ESP_OK;
}

static esp_err_t write_config(uint16_t value)
{
    const uint8_t buf[] = {REG_CONFIG, value >> 8, value & 0xFF};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), s_timeout_ms);
}

esp_err_t tmp112_init(const tmp112_config_t *config)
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

    uint16_t current = 0;
    esp_err_t err = read_reg16(REG_CONFIG, &current);
    /* Compared with SD and OS masked out: both are ours to have set on an
     * earlier wake (OS reads 1 once a one-shot is done). */
    const uint16_t ours = CONFIG_SD | CONFIG_OS;
    if (err == ESP_OK && (current & ~ours) != (CONFIG_RESET & ~ours)) {
        ESP_LOGW(TAG, "config 0x%04X, expected 0x%04X - another part, or written "
                      "by someone else", current, CONFIG_RESET);
    }
    /* Keep whatever resolution, rate and alert settings the part has, and
     * only add SD - the one bit this driver has an opinion about. OS is a
     * trigger, never part of the stored value. */
    s_config_sd = (current | CONFIG_SD) & ~CONFIG_OS;
    if (err == ESP_OK) {
        err = write_config(s_config_sd);
    }
    if (err != ESP_OK) {
        /* Not left half-initialised: a device that never answered stays off
         * the bus, and a retry starts from scratch. */
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        ESP_LOGE(TAG, "no answer at 0x%02X: %s", config->device_address,
                 esp_err_to_name(err));
    }
    return err;
}

esp_err_t tmp112_deinit(void)
{
    ESP_RETURN_ON_FALSE(s_dev != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");

    ESP_RETURN_ON_ERROR(i2c_master_bus_rm_device(s_dev), TAG, "failed to remove device");
    s_dev = NULL;
    return ESP_OK;
}

esp_err_t tmp112_read(int32_t *temperature_centi_c)
{
    ESP_RETURN_ON_FALSE(s_dev != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(temperature_centi_c != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "out is NULL");

    ESP_RETURN_ON_ERROR(write_config(s_config_sd | CONFIG_OS), TAG, "trigger");
    vTaskDelay(pdMS_TO_TICKS(CONVERSION_MS));

    /* OS reads 0 while the conversion runs. Without this check a trigger
     * that never took effect would return the previous conversion's value -
     * plausible-looking and old. */
    uint16_t config = 0;
    for (int attempt = 0;; attempt++) {
        ESP_RETURN_ON_ERROR(read_reg16(REG_CONFIG, &config), TAG, "config after trigger");
        if (config & CONFIG_OS) {
            break;
        }
        ESP_RETURN_ON_FALSE(attempt < POLL_RETRIES, ESP_ERR_TIMEOUT, TAG,
                            "conversion not done (config 0x%04X)", config);
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }

    uint16_t raw = 0;
    ESP_RETURN_ON_ERROR(read_reg16(REG_TEMP, &raw), TAG, "temperature");
    /* 12-bit two's complement, left-aligned. The arithmetic shift keeps the
     * sign; 0.0625 degC = 6.25 hundredths per count. */
    const int32_t counts = (int16_t)raw >> 4;
    *temperature_centi_c = counts * 625 / 100;
    return ESP_OK;
}
