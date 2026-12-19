#pragma once

#include "esp_err.h"

/* Arm /INT after configuring the timer; release it before using digital GPIO. */
esp_err_t charger_wakeup_arm(void);
esp_err_t charger_wakeup_release(void);
