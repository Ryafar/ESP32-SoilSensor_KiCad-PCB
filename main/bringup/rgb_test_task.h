/* Bring-up task for the RGB status LED and the K2 user button.
 *
 * Cycles red, green, blue, off while the LED is powered. Each press of K2
 * (GPIO9) switches the LED's supply FET off or on through rgb_deinit() /
 * rgb_init(), so one run answers three questions:
 *   - do the colours match the log (byte order, data on GPIO15)?
 *   - does K2 reach the MCU? Every press logs a line
 *   - does the FET really cut the LED? While "powered off" the LED must be
 *     fully dark, and a meter on the 3.3 V supply should see the current drop
 *
 * Expects rgb_init() to have run already with the config passed in.
 */
#pragma once

#include "rgb.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const rgb_config_t *rgb; // re-used to power the LED back up
    int button_gpio;         // active low, pulled up on the board
} rgb_test_config_t;

/* arg is an rgb_test_config_t that outlives the task. */
void rgb_test_task(void *arg);

#ifdef __cplusplus
}
#endif
