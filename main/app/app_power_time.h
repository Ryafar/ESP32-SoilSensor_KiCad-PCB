#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint64_t awake_us;
    uint64_t asleep_us;
    uint64_t sleep_started_us;
    uint64_t awake_offset_us;
    bool sleep_pending;
} app_power_time_t;

static inline void app_power_time_reset(app_power_time_t *state, uint64_t boot_awake_us)
{
    state->awake_us = 0;
    state->asleep_us = 0;
    state->awake_offset_us = boot_awake_us;
}

static inline uint64_t app_power_time_awake_us(const app_power_time_t *state,
                                               uint64_t boot_awake_us)
{
    return state->awake_us + boot_awake_us - state->awake_offset_us;
}

static inline bool app_power_time_wake(app_power_time_t *state, bool deep_sleep_wake,
                                       uint64_t rtc_now_us, uint64_t boot_awake_us)
{
    const bool pending = state->sleep_pending;
    state->sleep_pending = false;
    state->awake_offset_us = 0;
    if (!deep_sleep_wake) {
        return true;
    }
    if (!pending || rtc_now_us < state->sleep_started_us ||
        rtc_now_us - state->sleep_started_us < boot_awake_us) {
        return false;
    }
    state->asleep_us += rtc_now_us - state->sleep_started_us - boot_awake_us;
    return true;
}

static inline void app_power_time_sleep(app_power_time_t *state, uint64_t rtc_now_us,
                                        uint64_t boot_awake_us)
{
    state->awake_us = app_power_time_awake_us(state, boot_awake_us);
    state->sleep_started_us = rtc_now_us;
    state->sleep_pending = true;
}
