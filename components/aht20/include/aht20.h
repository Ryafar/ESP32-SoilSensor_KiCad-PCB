/* Aosong AHT20 - air temperature and relative humidity, I2C.
 *
 * Chip driver: calibration check, one triggered measurement, CRC. No policy -
 * whether a reading taken while the charger warms the board is worth
 * reporting is the application's decision, not this driver's.
 *
 * The part has no sleep command and needs none: between measurements it sits
 * idle at well under a microamp, so there is nothing to switch off before deep
 * sleep. A measurement is triggered, waited out and read inside aht20_read();
 * nothing keeps running afterwards.
 *
 * The I2C bus is borrowed. The caller creates the master bus and passes the
 * handle in; this driver only adds itself as a device on it.
 */
#pragma once

#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AHT20_I2C_ADDR_DEFAULT 0x38 // fixed in the part, no address pin

typedef struct {
    i2c_master_bus_handle_t bus; // borrowed, created and owned by the caller
    uint16_t device_address;     // AHT20_I2C_ADDR_DEFAULT
    uint32_t scl_speed_hz;
    int timeout_ms;              // per transaction
} aht20_config_t;

/* Hundredths, not floats: exact, and the log path needs no float formatting. */
typedef struct {
    int32_t temperature_centi_c;  // 2512 = 25.12 degC
    int32_t humidity_centi_pct;   // 4830 = 48.30 %RH
} aht20_reading_t;

/* Adds the sensor as a device on the given bus. Does not talk to it.
 *
 * The datasheet wants 40 ms between power-up and the first command. On a
 * board that powers the part from the always-on rail that is long over by the
 * time the application starts - the bootloader alone takes longer - so the
 * driver does not wait for it. */
esp_err_t aht20_init(const aht20_config_t *config);

esp_err_t aht20_deinit(void);

/* One measurement: checks the calibration bit (sends the init command if it
 * is missing), triggers, waits ~80 ms for the conversion, reads, checks the
 * CRC. Blocks for that long.
 *
 * ESP_ERR_INVALID_CRC: the bytes arrived corrupted - a bus problem, not a
 * sensor value. ESP_ERR_TIMEOUT: the part stayed busy. ESP_FAIL: still not
 * calibrated after the init command, which the datasheet does not expect from
 * a good part. In every error case *out is left untouched. */
esp_err_t aht20_read(aht20_reading_t *out);

#ifdef __cplusplus
}
#endif
