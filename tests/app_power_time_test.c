#include "../main/app/app_power_time.h"

int main(void)
{
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
    app_power_time_t state = {0};
    CHECK(app_power_time_wake(&state, false, 1000000, 100000));
    app_power_time_sleep(&state, 5000000, 4000000);
    CHECK(app_power_time_wake(&state, true, 66000000, 1000000));
    CHECK(state.awake_us == 4000000);
    CHECK(state.asleep_us == 60000000);
    app_power_time_sleep(&state, 70000000, 5000000);
    CHECK(app_power_time_wake(&state, true, 72000000, 1000000));
    CHECK(state.awake_us == 9000000);
    CHECK(state.asleep_us == 61000000);
    app_power_time_sleep(&state, 80000000, 2000000);
    CHECK(!app_power_time_wake(&state, true, 79000000, 1000000));
    CHECK(state.asleep_us == 61000000);
    CHECK(!app_power_time_wake(&state, true, 90000000, 1000000));
    CHECK(state.asleep_us == 61000000);
    app_power_time_sleep(&state, 100000000, 3000000);
    CHECK(app_power_time_wake(&state, false, 110000000, 1000000));
    CHECK(state.asleep_us == 61000000);

    app_power_time_reset(&state, 2000000);
    CHECK(app_power_time_awake_us(&state, 2000000) == 0);
    CHECK(state.asleep_us == 0);
    CHECK(app_power_time_awake_us(&state, 5000000) == 3000000);
    app_power_time_reset(&state, 6000000);
    CHECK(app_power_time_awake_us(&state, 7000000) == 1000000);
    app_power_time_sleep(&state, 120000000, 8000000);
    CHECK(app_power_time_wake(&state, true, 131000000, 1000000));
    CHECK(state.awake_us == 2000000);
    CHECK(state.asleep_us == 10000000);
    CHECK(app_power_time_awake_us(&state, 2000000) == 4000000);
#undef CHECK
    return 0;
}
