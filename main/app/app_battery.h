#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool initialized;
    int peak_mv;
    uint32_t peak_at_s;
} app_battery_runtime_t;

/* Voltage-based estimate, not a fuel gauge. -1 means no valid reading. */
static inline int app_battery_percent(int millivolts, int32_t empty_mv, int32_t full_mv)
{
    if (millivolts < 0 || empty_mv < 0 || full_mv <= empty_mv) {
        return -1;
    }
    if (millivolts <= empty_mv) {
        return 0;
    }
    if (millivolts >= full_mv) {
        return 100;
    }
    return (int)(((int64_t)millivolts - empty_mv) * 100 / (full_mv - empty_mv));
}

/* Extrapolate the observed voltage drop to the actual shutdown threshold.
 * A fresh charge starts a new history; -1 means there is not enough history. */
static inline int app_battery_runtime_update(app_battery_runtime_t *state, int millivolts,
                                             bool usb_present, uint32_t now_s, int shutdown_mv)
{
    if (millivolts < 0 || shutdown_mv < 0) {
        return -1;
    }
    if (!state->initialized || usb_present || now_s < state->peak_at_s ||
        millivolts > state->peak_mv) {
        state->initialized = true;
        state->peak_mv = millivolts;
        state->peak_at_s = now_s;
        return -1;
    }
    if (millivolts <= shutdown_mv) {
        return 0;
    }
    const uint32_t elapsed_s = now_s - state->peak_at_s;
    if (elapsed_s < 3600 || millivolts >= state->peak_mv) {
        return -1;
    }
    const uint64_t remaining_mv = (uint64_t)(millivolts - shutdown_mv);
    const uint64_t drop_mv = (uint64_t)(state->peak_mv - millivolts);
    const uint64_t seconds = (uint64_t)elapsed_s * remaining_mv / drop_mv;
    const uint64_t hours = (seconds + 1800) / 3600;
    /* Four day digits are the largest value that fits beside the icon. */
    return hours / 24 > 9999 ? -1 : (int)hours;
}

/* Identical keys correspond to identical text on the display. */
static inline int app_battery_runtime_display_key(int hours)
{
    return hours < 24 ? hours : 24 + hours / 24;
}
