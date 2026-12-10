/* Bring-up task for the AHT20 air temperature / humidity sensor (U9).
 *
 * Round 2: the part itself was proven with raw I2C in round 1 (bring-up §8).
 * This runs the components/aht20 driver instead and logs every 2 s, so the
 * driver is checked against the numbers the raw sequence gave.
 *
 * What to look for:
 *   - no "aht20_read failed". A "not calibrated - sending init" warning from
 *     the driver is allowed once; repeated, it means a bad part
 *   - "CRC bad 0" throughout. Failures point at the bus, not the sensor
 *   - "read took" ~90-110 ms: the 80 ms conversion plus I2C. Far more means
 *     the busy retries are kicking in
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
