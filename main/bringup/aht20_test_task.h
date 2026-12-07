/* Bring-up task for the AHT20 air temperature / humidity sensor (U9).
 *
 * Talks to the chip directly with the datasheet sequence - status, calibration
 * check, trigger, read, CRC - and logs temperature and humidity every 2 s. No
 * driver component yet: this answers whether the part works on this board,
 * the reusable driver comes after.
 *
 * What to look for:
 *   - "calibrated" in the status at start. If the bit is missing the task
 *     sends the init command; still missing afterwards means a bad part
 *   - CRC ok on every reading. Failures point at the bus, not the sensor
 *   - plausible room values: roughly 18-28 degC, 30-60 %RH
 *   - breathe on the sensor (bottom edge, right of the USB-C socket): RH has
 *     to jump by tens of percent within a few seconds and fall back slowly.
 *     That proves the reading comes from this part and not a stuck value
 *   - temperature a few degrees above the room is expected: the sensor sits
 *     ~8 mm from the charger and on the same board as the ESP32
 *
 * Expects the I2C bus to exist; adds its own device on it.
 */
#pragma once

#include <stdint.h>

#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    i2c_master_bus_handle_t bus; // borrowed, owned by bringup.c
    uint16_t address;            // 0x38, fixed in the part
    uint32_t scl_speed_hz;
} aht20_test_config_t;

/* arg is an aht20_test_config_t that outlives the task. */
void aht20_test_task(void *arg);

#ifdef __cplusplus
}
#endif
