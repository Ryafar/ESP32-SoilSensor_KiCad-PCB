/* Setup mode: the device's own access point and the settings page
 * (product design §8).
 *
 * Opens the access point SoilSensor-xxxxxx with the per-device setup password,
 * serves one form on http://192.168.4.1, and blocks until the form was saved
 * or the session timed out. Either way the caller restarts: on a save the new
 * settings take effect from a clean boot, on a timeout nothing changed and the
 * normal cycle runs. Not returning into the normal cycle in the same boot is
 * deliberate - the access point and the station interface would otherwise
 * have to be torn down and rebuilt inside one wake, which is all risk and no
 * gain for something that happens a handful of times in a device's life.
 *
 * Once the access point is up, the screen shows a QR code that joins it. Not
 * here yet (§8.8): text under the code (the canvas has no font), the DNS
 * server that makes phones open the page by themselves (step 6), "measure
 * now".
 */
#pragma once

typedef enum {
    APP_SETUP_SAVED,     // new settings are in NVS
    APP_SETUP_TIMED_OUT, // nobody saved within the session time, nothing changed
    APP_SETUP_FAILED,    // the access point or the server did not come up
} app_setup_result_t;

/* Blocks for up to the session time. Needs NVS initialised and the settings
 * loaded - the form starts from the current values. */
app_setup_result_t app_setup_run(void);
