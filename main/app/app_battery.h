#pragma once

#include <stdint.h>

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
