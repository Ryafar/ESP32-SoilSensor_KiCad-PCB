/* Bring-up task for the rev 0.2.0 soil electrode.
 *
 * The circuit: a square wave on SOIL_PWM drives R4 (10k) into the electrode,
 * whose capacitance to the soil forms an RC low-pass with it. A peak detector
 * (BAT46 into 1 nF || 1 MOhm) turns what is left of the amplitude into a DC
 * level on SOIL_MEAS. More water, more capacitance, lower voltage.
 *
 * Nobody knows yet which drive frequency gives a useful reading, so this task
 * does not pick one. Every round it measures:
 *   - off   PWM pin held low. Must read ~0 mV, otherwise something other than
 *           the PWM charges the detector
 *   - DC    PWM pin held high. The ceiling: no attenuation at all, just
 *           3.3 V minus the diode drop. Every PWM reading is a fraction of it
 *   - a sweep from 100 kHz to 2 MHz, 50 % duty
 * and logs the whole round as one line, so rounds can be compared while the
 * spike is in air, in a hand, in dry and in wet soil. The task walks through
 * those four situations itself: it says what to do, tags every line with the
 * current one, and K2 moves on to the next.
 *
 * What to look for: a frequency where air reads high and wet reads clearly
 * lower. Too low and every case reads close to DC (the RC passes everything);
 * too high and every case reads close to off (the RC passes nothing).
 */
#pragma once

#include "esp_adc/adc_oneshot.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    adc_oneshot_unit_handle_t adc; // borrowed, owned by bringup.c
    int meas_gpio;                 // peak detector output, must be an ADC1 pin
    int pwm_gpio;                  // drive to the electrode
    int button_gpio;               // K2, active low: advances to the next step
} soil_test_config_t;

/* arg is a soil_test_config_t that outlives the task. */
void soil_test_task(void *arg);

#ifdef __cplusplus
}
#endif
