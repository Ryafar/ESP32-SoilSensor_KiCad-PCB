/* Bring-up task for the BQ25186 charger.
 *
 * Read-only: probes the chip on I2C, dumps every register once, then logs the
 * status registers - every 10 s, and immediately whenever /INT pulses. It
 * writes nothing to the charger and drives no pin, so it is safe to run with
 * or without a cell attached.
 *
 * Questions for rev 0.2.0:
 *   - does /INT arrive on GPIO2? Plug or unplug USB: each should log an
 *     "/INT pulse" line. None at all means the pulse is not reaching the pin
 *   - does K3 reach the charger? A short press should set WAKE1_FLAG (STAT1
 *     bit 1), a longer one WAKE2_FLAG (bit 0) - both clear on read
 *   - does the board charge with no firmware help? With USB in, the /CE line
 *     should read 0 (R23 pull-down) and, with a cell attached, CHG_STAT in
 *     STAT0 bits 6:5 should read 01 or 10, not 11
 *
 * Expects bq25186_init() to have run already.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int int_gpio;        // charger /INT, active low, pulses for ~128 us
    int power_good_gpio; // input, sampled for the log
    int ce_gpio;         // /CE, sampled as an input only - never driven here
} charger_test_config_t;

/* arg is a charger_test_config_t that outlives the task. */
void charger_test_task(void *arg);

#ifdef __cplusplus
}
#endif
