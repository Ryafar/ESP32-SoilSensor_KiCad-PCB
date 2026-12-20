#include "../main/app/app_battery.h"

int main(void)
{
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
    CHECK(app_battery_percent(3100, 3200, 4200) == 0);
    CHECK(app_battery_percent(3200, 3200, 4200) == 0);
    CHECK(app_battery_percent(3700, 3200, 4200) == 50);
    CHECK(app_battery_percent(4200, 3200, 4200) == 100);
    CHECK(app_battery_percent(4300, 3200, 4200) == 100);
    CHECK(app_battery_percent(3750, 3500, 4000) == 50);
    CHECK(app_battery_percent(-1, 3200, 4200) == -1);
    CHECK(app_battery_percent(3700, 4200, 3200) == -1);
    CHECK(app_battery_percent(3700, 3200, 3200) == -1);

    app_battery_runtime_t runtime = {0};
    CHECK(app_battery_runtime_update(&runtime, 4100, false, 0, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, 4000, false, 1800, 3300) == 4);
    CHECK(app_battery_runtime_update(&runtime, 4000, false, 3600, 3300) == 7);
    CHECK(app_battery_runtime_update(&runtime, 3900, false, 7200, 3300) == 6);
    CHECK(app_battery_runtime_update(&runtime, -1, false, 7300, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, 3900, false, 10800, 3300) == 9);
    CHECK(app_battery_runtime_update(&runtime, 4200, false, 11000, 3300) == 9);
    CHECK(app_battery_runtime_update(&runtime, 4100, false, 14600, 3300) == 12);
    CHECK(app_battery_runtime_update(&runtime, 4000, true, 15000, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, 4000, false, 18600, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, -1, false, 19000, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, 4200, false, 19199, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, 4100, false, 19200, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, 4000, false, 22800, 3300) == 7);
    CHECK(app_battery_runtime_update(&runtime, 3300, false, 23000, 3300) == 0);
    CHECK(app_battery_runtime_update(&runtime, 4000, false, 23100, 3300) == 0);
    CHECK(app_battery_runtime_update(&runtime, 3900, false, 1, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, 3899, false, 2000000000, 3300) == -1);
    runtime = (app_battery_runtime_t){0};
    CHECK(app_battery_runtime_update(&runtime, 4000, false, 0, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, 4100, false, 1000, 3300) == -1);
    CHECK(app_battery_runtime_update(&runtime, 3900, false, 4500, 3300) == 8);

    CHECK(app_battery_runtime_display_key(-1) == -1);
    CHECK(app_battery_runtime_display_key(23) == 23);
    CHECK(app_battery_runtime_display_key(24) == 25);
    CHECK(app_battery_runtime_display_key(47) == 25);
    CHECK(app_battery_runtime_display_key(48) == 26);
#undef CHECK
    return 0;
}
