#include "../main/app/app_setup_button.h"

int main(void)
{
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
    setup_button_t button = {0};
    CHECK(!setup_button_update(&button, true));
    CHECK(!setup_button_update(&button, true));
    CHECK(!setup_button_update(&button, false));
    CHECK(!setup_button_update(&button, true));
    CHECK(!setup_button_update(&button, false));
    CHECK(!setup_button_update(&button, false));
    CHECK(!setup_button_update(&button, true));
    CHECK(!setup_button_update(&button, false));
    CHECK(!setup_button_update(&button, true));
    CHECK(setup_button_update(&button, true));
#undef CHECK
    return 0;
}
