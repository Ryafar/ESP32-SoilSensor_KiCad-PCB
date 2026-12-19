/* Bring-up check for the undervoltage screen.
 *
 * Draws the low-battery skull with its "BITTE AUFLADEN" text on the real panel,
 * so it can be judged by eye without draining a cell below BATTERY_SHIP_MODE_MV.
 * It uses the application's own drawing code (main/app/app_screen.c is compiled
 * into the bring-up build for this, see main/CMakeLists.txt), so what shows up
 * here is exactly what the device leaves on the glass before ship mode.
 *
 * Runs once and puts the panel to sleep; the picture stays on the glass.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* FreeRTOS task entry point. Deletes itself when the screen is shown. */
void undervoltage_test_task(void *arg);

#ifdef __cplusplus
}
#endif
