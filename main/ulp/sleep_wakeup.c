#include "ulp_lp_core.h"
#include "ulp_lp_core_gpio.h"
#include "ulp_lp_core_utils.h"

int main(void)
{
    /* Clear the latched edge first, or it would retrigger the LP core. */
    ulp_lp_core_gpio_clear_intr_status();
    ulp_lp_core_wakeup_main_processor();
    return 0;
}
