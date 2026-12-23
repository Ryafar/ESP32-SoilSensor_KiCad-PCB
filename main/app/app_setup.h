/* Setup mode: the device's own access point and the settings page
 * (product design §8).
 *
 * Opens the access point SoilSensor-xxxxxx with the per-device setup password,
 * serves one form on http://192.168.4.1, and blocks until the form was saved
 * the session timed out, or K2 cancels. Either way the caller restarts: on a save the new
 * settings take effect from a clean boot, on a timeout nothing changed and the
 * normal cycle runs. Not returning into the normal cycle in the same boot is
 * deliberate - the access point and the station interface would otherwise
 * have to be torn down and rebuilt inside one wake, which is all risk and no
 * gain for something that happens a handful of times in a device's life.
 *
 * Once the access point is up, the screen shows a QR code that joins it.
 */
#pragma once

#include <stdint.h>

typedef enum {
    APP_SETUP_SAVED,     // new settings are in NVS
    APP_SETUP_TIMED_OUT, // nobody saved within the session time, nothing changed
    APP_SETUP_CANCELLED, // K2 pressed; settings unchanged unless a save completed
    APP_SETUP_FAILED,    // the access point or the server did not come up
} app_setup_result_t;

/* Product design §8.5: the full session. Long enough to find the phone, read
 * the router's password off the back of it and type it in. */
#define APP_SETUP_SESSION_MS (10 * 60 * 1000)

/* Blocks until the form is saved, K2 cancels, or the session times out.
 * Needs NVS initialised and the settings loaded - the form starts from the
 * current values.
 *
 * unopened_ms is how long the session waits for the page to be opened at all;
 * the first page request extends it to APP_SETUP_SESSION_MS from then on, so a
 * short session never ends while someone is typing. Pass APP_SETUP_SESSION_MS
 * for no shorter limit. */
app_setup_result_t app_setup_run(uint32_t unopened_ms);
