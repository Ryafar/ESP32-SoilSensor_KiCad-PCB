/* Capacitive soil electrode in the spike (board rev 0.2.0).
 *
 * A square wave drives a series resistor into the electrode's capacitance to
 * the soil; a peak detector after it turns what is left of the amplitude into a
 * DC level on the ADC pin. Wetter soil means more capacitance, more
 * attenuation, a lower voltage. The usable range is not 0-3.3 V: fully
 * attenuated, the detector still sees the square wave's mean (half the supply),
 * so the floor sits near 1.6 V.
 *
 * The drive only runs while a reading is taken - PWM on, settle, average, PWM
 * stopped low - on every exit path, error paths included. Stopped low, the
 * detector discharges through its bleed resistor and nothing flows between
 * readings.
 *
 * Borrowed, not owned: the ADC unit (soil and battery are two channels of the
 * same ADC1), and the LEDC timer and channel, which the entry point assigns so
 * that two drivers can never be handed the same one.
 *
 * Calibration is two points, dry and wet, passed in at init. The mapping
 * between them is linear and clamped - not physically exact, but the number is
 * a gardening aid, not an instrument reading.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/ledc.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    adc_oneshot_unit_handle_t adc; // borrowed, created by the entry point
    int meas_gpio;                 // ADC input from the peak detector
    int pwm_gpio;                  // square wave to the electrode
    uint32_t pwm_freq_hz;          // drive frequency, 50 % duty
    ledc_timer_t ledc_timer;       // assigned by the entry point
    ledc_channel_t ledc_channel;   // assigned by the entry point
    int settle_ms;                 // drive on, before converting
    int samples;                   // conversions averaged per reading
    int dry_mv;                    // dry end, the high voltage
    int wet_mv;                    // wet end, the low voltage
} soil_config_t;

typedef struct {
    int millivolts; // what the detector actually output, the honest number
    int percent;    // 0-100 between wet_mv and dry_mv, -1 if uncalibrated
} soil_reading_t;

/* Claims the PWM pin for LEDC and parks it low before anything else, so the
 * electrode is never driven outside a reading. */
esp_err_t soil_init(const soil_config_t *config);

/* Stops the drive low and releases the calibration. */
esp_err_t soil_deinit(void);

esp_err_t soil_read(soil_reading_t *out);

#ifdef __cplusplus
}
#endif
