/* Bring-up task for the TMP112 soil temperature sensor (U2) at the spike tip.
 *
 * Two questions, in order:
 *   1. Is the part there and is it a TMP112? The configuration register must
 *      read 0x60A0 at reset (12-bit, 4 Hz continuous). A few readings in that
 *      default mode follow.
 *   2. Does one-shot mode work? The application will keep the sensor shut
 *      down (~0.5 uA instead of ~10 uA) and trigger a single conversion per
 *      wake, so after the first readings the task switches to exactly that and
 *      stays there. Each line shows the one-shot result next to the OS bit
 *      read back after the wait.
 *
 * What to look for:
 *   - config 0x60A0. Anything else: wrong part, or something wrote to it
 *   - continuous and one-shot readings agree within a tenth of a degree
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
