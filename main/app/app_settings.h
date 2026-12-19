/* What the user decides about this device, as opposed to what the board is
 * (product design §8.4).
 *
 * Every value comes from the first of three places that has it:
 *
 *   1. NVS, namespace "settings" - written by setup mode
 *   2. main/secrets.h            - network values only, for development boards
 *   3. main/config.h             - everything else
 *
 * so a board with an empty NVS behaves exactly like a firmware that never had
 * settings, and callers read app_settings() without caring where a value came
 * from. The load logs the source of every value; passwords are logged as
 * "set" or "empty", never in clear.
 *
 * Read-only after app_settings_load(). Changing a setting is a setup-mode
 * operation that ends in a restart, which is what lets everything else treat
 * the settings as constants for the whole wake: the discovery configuration
 * sent to Home Assistant can never disagree with what the payload contains.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* Buffer sizes include the terminator. The limits are the protocol's: 32 bytes
 * of SSID and 63 of WPA2 passphrase are what 802.11 allows. */
#define APP_SETTINGS_SSID_LEN     33
#define APP_SETTINGS_WIFI_PW_LEN  64
#define APP_SETTINGS_URI_LEN      128
#define APP_SETTINGS_MQTT_CRED_LEN 65
#define APP_SETTINGS_NAME_LEN     33
#define APP_BATTERY_MV_MIN        2400
#define APP_BATTERY_MV_MAX        4400

/* Which status colours the LED shows. Feedback to a button press is not a
 * status and always shows. Stored as a number: the values are the format. */
typedef enum {
    APP_LED_OFF = 0,
    APP_LED_WARNINGS = 1, // low battery and faults only
    APP_LED_ALL = 2,      // also boot, measuring, charging
} app_led_mode_t;

typedef struct {
    /* Network. `offline` is the "Use without WiFi" choice (§8.5): it counts
     * as configured, and the radio never comes up. */
    bool offline;
    char wifi_ssid[APP_SETTINGS_SSID_LEN];
    char wifi_password[APP_SETTINGS_WIFI_PW_LEN];
    char mqtt_uri[APP_SETTINGS_URI_LEN];          // "mqtt://host:port"
    char mqtt_username[APP_SETTINGS_MQTT_CRED_LEN]; // empty = anonymous
    char mqtt_password[APP_SETTINGS_MQTT_CRED_LEN];

    /* Identity: only the Home Assistant device name. Topics and entity ids
     * stay derived from the MAC, so a rename never creates a second device. */
    char device_name[APP_SETTINGS_NAME_LEN];

    /* Optional measurements. Off means not read, not sent, and removed from
     * Home Assistant - not "read and hidden". Soil moisture and the battery
     * are not optional: moisture is what the device is for, and the battery
     * reading decides whether anything else may run at all. */
    bool soil_temperature; // TMP112 at the spike tip
    bool air;              // AHT20: temperature and humidity, one part, one switch

    /* Screen. */
    bool screen_climate;   // climate row under the moisture bar
    bool screen_battery_runtime; // estimated remaining time beside the battery icon

    /* Status LED. */
    uint32_t led_mode;       // app_led_mode_t
    uint32_t led_brightness; // 1-255, scales every colour

    /* Timing. */
    uint32_t interval_s;     // between measurements
    uint32_t publish_every;  // every n-th measurement talks to the broker
    bool deep_sleep;         // false = stay awake and measure in a loop (bench mode)

    /* Hardware. The charge current follows from the capacity, see
     * app_settings_charge_current_ma(). */
    uint32_t battery_mah;
    bool battery_confirmed; // capacity came from setup (NVS), not a default; not stored
    int32_t battery_empty_mv; // 0% display / reporting estimate
    int32_t battery_full_mv;  // 100% display / reporting estimate

    /* Soil calibration, the probe's output at the two ends of the scale. */
    int32_t soil_dry_mv;
    int32_t soil_wet_mv;

    /* Incremented by every save; 0 = never saved. Diagnostic only - it says
     * in the log whether and how often this device was set up. */
    uint32_t generation;
} app_settings_t;

/* Fills in the settings for this wake. NVS must already be initialised; if it
 * is not readable, every value falls back as if nothing had been saved, which
 * is always a working device. An out-of-range value in NVS is ignored with a
 * warning rather than trusted. */
void app_settings_load(void);

const app_settings_t *app_settings(void);

/* True if the device knows what to do with its radio: either a WiFi network
 * and a broker, or the explicit offline choice. False is the unconfigured
 * device that setup mode starts on by itself (§8.1). */
bool app_settings_is_configured(void);

/* True if this wake should bring the radio up at all. */
bool app_settings_use_network(void);

/* 0.5 C of the configured capacity, capped at what the charger can deliver -
 * once the capacity was entered in setup. Before that, the capacity is only
 * config.h's guess, and the current is CHARGE_CURRENT_UNCONFIRMED_MA. */
uint32_t app_settings_charge_current_ma(void);

/* NULL if every field is in range, else the name of the first one that is
 * not - for the setup page to show next to the input. Save runs the same
 * check, so the page cannot accept what save would refuse. */
const char *app_settings_invalid_field(const app_settings_t *settings);

/* Validates and writes every field, increments the generation, commits. Does
 * not change the settings of the running wake - the caller restarts.
 * Also retires the setup password, so the next setup session gets a new one
 * and a QR code someone kept does not open it (product design §8.3). */
esp_err_t app_settings_save(const app_settings_t *settings);

/* The access point password for setup mode, per device, not per session: a
 * QR code drawn before shipping has to stay valid (§8.3). Generated and stored
 * on first use; out must hold APP_SETTINGS_SETUP_PW_LEN bytes. If NVS cannot
 * store it, a fresh one is still returned - setup works, only the next session
 * will not reuse it. */
#define APP_SETTINGS_SETUP_PW_LEN 11 // 10 characters
void app_settings_setup_password(char *out);

/* Erases the namespace. After a restart the device is back to secrets.h and
 * config.h - unconfigured, on a board built without credentials. */
esp_err_t app_settings_factory_reset(void);
