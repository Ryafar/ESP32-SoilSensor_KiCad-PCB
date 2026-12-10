/* TI TMP112 - digital temperature sensor, I2C, register-compatible with the
 * TMP102.
 *
 * Chip driver for the one mode a battery device wants: the part is kept in
 * shutdown (~0.5 uA instead of ~10 uA continuous) and each tmp112_read()
 * triggers exactly one conversion. tmp112_init() puts it there, so from then
 * on nothing has to be switched off before deep sleep - it is already off.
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

#define TMP112_I2C_ADDR_DEFAULT 0x48 // ADD0 to GND; 0x49-0x4B for the other straps

typedef struct {
    i2c_master_bus_handle_t bus; // borrowed, created and owned by the caller
    uint16_t device_address;
    uint32_t scl_speed_hz;
    int timeout_ms;              // per transaction
} tmp112_config_t;

/* Adds the sensor to the bus, reads its configuration register to prove it
 * answers, and puts it into shutdown. Unlike most init functions here this
 * one talks to the part - because leaving it in its power-up mode (4 Hz
 * continuous) would cost 20x the shutdown current for the rest of the run.
 *
 * A configuration other than the TMP112 reset value (0x60A0) is logged, not
 * rejected: after a deep-sleep wake the part is still in the shutdown this
 * driver put it in, which reads 0x61A0. */
esp_err_t tmp112_init(const tmp112_config_t *config);

/* Removes the device. The part stays in shutdown. */
esp_err_t tmp112_deinit(void);

/* One-shot conversion: trigger, wait ~40 ms, confirm the conversion finished,
 * read. 12 bits, 0.0625 degC per step, returned in hundredths (truncated
 * towards zero). Blocks for the conversion time.
 *
 * ESP_ERR_TIMEOUT: the OS bit never reported the conversion done; *out is
 * left untouched rather than handed a stale value from an earlier one. */
esp_err_t tmp112_read(int32_t *temperature_centi_c);

#ifdef __cplusplus
}
#endif
