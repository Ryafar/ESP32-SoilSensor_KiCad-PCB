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
#undef CHECK
    return 0;
}
