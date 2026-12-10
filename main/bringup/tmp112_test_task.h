/* Bring-up task for the TMP112 soil temperature sensor (U2) at the spike tip.
 *
 * Round 2: identity and continuous mode were proven with raw I2C in round 1
 * (bring-up §8). This runs the components/tmp112 driver instead - shutdown
 * plus one conversion per read, the application's mode - every 2 s.
 *
 * What to look for:
 *   - no warning from tmp112_init about the config register. After a reset
 *     without power loss it may read 0x61A0 or 0xE1A0 (shutdown left over
 *     from the previous run); the driver accepts both silently
 *   - "read took" ~40-50 ms and "failed 0". ESP_ERR_TIMEOUT means the OS bit
 *     never reported a finished conversion
 *   - the same value the raw test gave in the same room, within a tenth
 *   - room temperature, and a few degrees BELOW the AHT20 if both run: the
 *     tip is 9 cm from the charger and the ESP32, the AHT20 is right next to
 *     them
 *   - hold the spike tip between two fingers: the value has to climb towards
 *     30+ degC within half a minute and fall back after release. That proves
 *     the reading comes from the tip, through the four traces in the spike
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
    uint16_t address;            // 0x48 with ADD0 to GND
    uint32_t scl_speed_hz;
} tmp112_test_config_t;

/* arg is a tmp112_test_config_t that outlives the task. */
void tmp112_test_task(void *arg);

#ifdef __cplusplus
}
#endif
