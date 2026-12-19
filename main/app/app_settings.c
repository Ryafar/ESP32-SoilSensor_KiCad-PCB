#include "app_settings.h"

#include <inttypes.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"

#include "config.h"
#include "secrets.h"

static const char *TAG = "app_settings";

#define NAMESPACE "settings"

/* NVS keys, at most 15 characters each. Renaming one orphans what is stored
 * under the old name, so they are part of the stored format, not of the code. */
#define KEY_OFFLINE      "offline"
#define KEY_WIFI_SSID    "wifi_ssid"
#define KEY_WIFI_PW      "wifi_pw"
#define KEY_MQTT_URI     "mqtt_uri"
#define KEY_MQTT_USER    "mqtt_user"
#define KEY_MQTT_PW      "mqtt_pw"
#define KEY_NAME         "name"
#define KEY_SOIL_TEMP    "sens_soil_t"
#define KEY_AIR          "sens_air"
#define KEY_SCREEN_CLIM  "scr_climate"
#define KEY_SCREEN_BATT  "scr_batt_pct"
#define KEY_LED_MODE     "led_mode"
#define KEY_LED_BRIGHT   "led_bright"
#define KEY_INTERVAL     "interval_s"
#define KEY_PUBLISH      "publish_n"
#define KEY_DEEP_SLEEP   "deep_sleep"
#define KEY_BATTERY      "battery_mah"
#define KEY_BATT_EMPTY   "batt_empty_mv"
#define KEY_BATT_FULL    "batt_full_mv"
#define KEY_SOIL_DRY     "soil_dry_mv"
#define KEY_SOIL_WET     "soil_wet_mv"
#define KEY_GENERATION   "generation"
#define KEY_SETUP_PW     "setup_pw"

/* Limits from product design §8.4. Checked on save and again on load: a value
 * in NVS that a later firmware considers out of range is not trusted. */
#define INTERVAL_MIN_S        60
#define INTERVAL_MAX_S        3600
#define PUBLISH_MIN           1
#define PUBLISH_MAX           12
#define BATTERY_MIN_MAH       100
#define BATTERY_MAX_MAH       2000
#define LED_BRIGHTNESS_MIN    1   // 0 would be "off" twice; that is the mode's job
#define LED_BRIGHTNESS_MAX    255
#define SOIL_MV_MIN           0
#define SOIL_MV_MAX           3300
#define WIFI_PW_MIN           8   // WPA2 passphrase; empty means an open network
#define CHARGE_CURRENT_MAX_MA 1000 // the BQ25186's ceiling

#define DEFAULT_DEVICE_NAME   "Soil Sensor"

static const char *const SRC_NVS = "NVS";
static const char *const SRC_SECRETS = "secrets.h";
static const char *const SRC_CONFIG = "config.h";

static app_settings_t s_settings;

static bool in_range_u32(uint32_t value, uint32_t min, uint32_t max)
{
    return value >= min && value <= max;
}

/* The one validation, shared by load and save so the two can never disagree.
 * Returns NULL if everything is in range, else the name of the first field
 * that is not - which is what the setup page will show next to the input. */
const char *app_settings_invalid_field(const app_settings_t *s)
{
    if (!s->offline) {
        const size_t ssid = strlen(s->wifi_ssid);
        const size_t pw = strlen(s->wifi_password);
        if (ssid == 0) {
            return "wifi_ssid";
        }
        if (pw != 0 && pw < WIFI_PW_MIN) {
            return "wifi_password";
        }
        if (strncmp(s->mqtt_uri, "mqtt://", 7) != 0 || strlen(s->mqtt_uri) <= 7) {
            return "mqtt_uri";
        }
    }
    if (strlen(s->device_name) == 0) {
        return "device_name";
    }
    if (s->led_mode > APP_LED_ALL ||
        !in_range_u32(s->led_brightness, LED_BRIGHTNESS_MIN, LED_BRIGHTNESS_MAX)) {
        return "led";
    }
    if (!in_range_u32(s->interval_s, INTERVAL_MIN_S, INTERVAL_MAX_S)) {
        return "interval_s";
    }
    if (!in_range_u32(s->publish_every, PUBLISH_MIN, PUBLISH_MAX)) {
        return "publish_every";
    }
    if (!in_range_u32(s->battery_mah, BATTERY_MIN_MAH, BATTERY_MAX_MAH)) {
        return "battery_mah";
    }
    if (s->battery_empty_mv < APP_BATTERY_MV_MIN ||
        s->battery_full_mv > APP_BATTERY_MV_MAX ||
        s->battery_empty_mv >= s->battery_full_mv) {
        return "battery_calibration";
    }
    /* Dry above wet: the probe's output falls as the soil gets wetter
     * (§7). The other way round, soil_read() would report no percentage. */
    if (s->soil_dry_mv < SOIL_MV_MIN || s->soil_dry_mv > SOIL_MV_MAX ||
        s->soil_wet_mv < SOIL_MV_MIN || s->soil_wet_mv >= s->soil_dry_mv) {
        return "soil_calibration";
    }
    return NULL;
}

/* --- Load helpers. Each returns the source it took the value from. -------- */

static const char *load_str(nvs_handle_t nvs, bool have_nvs, const char *key, char *out,
                            size_t len, const char *fallback, const char *fallback_src)
{
    if (have_nvs) {
        size_t size = len;
        const esp_err_t err = nvs_get_str(nvs, key, out, &size);
        if (err == ESP_OK) {
            return SRC_NVS;
        }
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "%s unreadable in NVS (%s), using %s", key, esp_err_to_name(err),
                     fallback_src);
        }
    }
    strlcpy(out, fallback, len);
    return fallback_src;
}

static const char *load_u32(nvs_handle_t nvs, bool have_nvs, const char *key, uint32_t *out,
                            uint32_t fallback, uint32_t min, uint32_t max)
{
    uint32_t value = 0;
    if (have_nvs && nvs_get_u32(nvs, key, &value) == ESP_OK) {
        if (in_range_u32(value, min, max)) {
            *out = value;
            return SRC_NVS;
        }
        ESP_LOGW(TAG, "%s = %" PRIu32 " in NVS is outside %" PRIu32 "-%" PRIu32
                      ", using config.h", key, value, min, max);
    }
    *out = fallback;
    return SRC_CONFIG;
}

static const char *load_i32(nvs_handle_t nvs, bool have_nvs, const char *key, int32_t *out,
                            int32_t fallback)
{
    int32_t value = 0;
    if (have_nvs && nvs_get_i32(nvs, key, &value) == ESP_OK) {
        *out = value;
        return SRC_NVS;
    }
    *out = fallback;
    return SRC_CONFIG;
}

static const char *load_bool(nvs_handle_t nvs, bool have_nvs, const char *key, bool *out,
                             bool fallback)
{
    uint8_t value = 0;
    if (have_nvs && nvs_get_u8(nvs, key, &value) == ESP_OK) {
        *out = value != 0;
        return SRC_NVS;
    }
    *out = fallback;
    return SRC_CONFIG;
}

static const char *set_or_empty(const char *s)
{
    return s[0] != '\0' ? "set" : "empty";
}

void app_settings_load(void)
{
    nvs_handle_t nvs = 0;
    const esp_err_t open_err = nvs_open(NAMESPACE, NVS_READONLY, &nvs);
    /* NOT_FOUND is the normal case for a board that was never set up: the
     * namespace only exists after the first save. */
    const bool have_nvs = open_err == ESP_OK;
    if (!have_nvs && open_err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "NVS not readable (%s) - every value from secrets.h / config.h",
                 esp_err_to_name(open_err));
    }

    app_settings_t *s = &s_settings;
    memset(s, 0, sizeof(*s));

    const char *src_offline = load_bool(nvs, have_nvs, KEY_OFFLINE, &s->offline, false);
    const char *src_ssid = load_str(nvs, have_nvs, KEY_WIFI_SSID, s->wifi_ssid,
                                    sizeof(s->wifi_ssid), SECRET_WIFI_SSID, SRC_SECRETS);
    const char *src_wifi_pw = load_str(nvs, have_nvs, KEY_WIFI_PW, s->wifi_password,
                                       sizeof(s->wifi_password), SECRET_WIFI_PASSWORD,
                                       SRC_SECRETS);
    const char *src_uri = load_str(nvs, have_nvs, KEY_MQTT_URI, s->mqtt_uri,
                                   sizeof(s->mqtt_uri), SECRET_MQTT_URI, SRC_SECRETS);
    const char *src_user = load_str(nvs, have_nvs, KEY_MQTT_USER, s->mqtt_username,
                                    sizeof(s->mqtt_username), SECRET_MQTT_USERNAME,
                                    SRC_SECRETS);
    const char *src_mqtt_pw = load_str(nvs, have_nvs, KEY_MQTT_PW, s->mqtt_password,
                                       sizeof(s->mqtt_password), SECRET_MQTT_PASSWORD,
                                       SRC_SECRETS);
    const char *src_name = load_str(nvs, have_nvs, KEY_NAME, s->device_name,
                                    sizeof(s->device_name), DEFAULT_DEVICE_NAME, SRC_CONFIG);
    const char *src_soil_t = load_bool(nvs, have_nvs, KEY_SOIL_TEMP, &s->soil_temperature,
                                       DEFAULT_SENSOR_SOIL_TEMPERATURE);
    const char *src_air = load_bool(nvs, have_nvs, KEY_AIR, &s->air, DEFAULT_SENSOR_AIR);
    const char *src_screen = load_bool(nvs, have_nvs, KEY_SCREEN_CLIM, &s->screen_climate,
                                       DEFAULT_SCREEN_CLIMATE);
    const char *src_batt = load_bool(nvs, have_nvs, KEY_SCREEN_BATT, &s->screen_battery_runtime,
                                     DEFAULT_SCREEN_BATTERY_RUNTIME);
    load_u32(nvs, have_nvs, KEY_LED_MODE, &s->led_mode,
             DEFAULT_LED_MODE, APP_LED_OFF, APP_LED_ALL);
    load_u32(nvs, have_nvs, KEY_LED_BRIGHT, &s->led_brightness,
             DEFAULT_LED_BRIGHTNESS, LED_BRIGHTNESS_MIN, LED_BRIGHTNESS_MAX);
    const char *src_interval = load_u32(nvs, have_nvs, KEY_INTERVAL, &s->interval_s,
                                        MEASUREMENT_INTERVAL_S, INTERVAL_MIN_S,
                                        INTERVAL_MAX_S);
    const char *src_publish = load_u32(nvs, have_nvs, KEY_PUBLISH, &s->publish_every,
                                       PUBLISH_EVERY_N_MEASUREMENTS, PUBLISH_MIN,
                                       PUBLISH_MAX);
    const char *src_sleep = load_bool(nvs, have_nvs, KEY_DEEP_SLEEP, &s->deep_sleep, true);
    const char *src_battery = load_u32(nvs, have_nvs, KEY_BATTERY, &s->battery_mah,
                                       BATTERY_CAPACITY_MAH, BATTERY_MIN_MAH,
                                       BATTERY_MAX_MAH);
    s->battery_confirmed = src_battery == SRC_NVS;
    const char *src_empty = load_i32(nvs, have_nvs, KEY_BATT_EMPTY, &s->battery_empty_mv,
                                     BATTERY_PERCENT_EMPTY_MV);
    const char *src_full = load_i32(nvs, have_nvs, KEY_BATT_FULL, &s->battery_full_mv,
                                    BATTERY_PERCENT_FULL_MV);
    const char *src_dry = load_i32(nvs, have_nvs, KEY_SOIL_DRY, &s->soil_dry_mv,
                                   SOIL_CALIBRATION_DRY_MV);
    const char *src_wet = load_i32(nvs, have_nvs, KEY_SOIL_WET, &s->soil_wet_mv,
                                   SOIL_CALIBRATION_WET_MV);
    if (have_nvs) {
        nvs_get_u32(nvs, KEY_GENERATION, &s->generation); // stays 0 if never saved
        nvs_close(nvs);
    }

    /* Two values only make sense together, and a pair from NVS that a later
     * firmware rejects goes back to the compiled pair as a whole rather than
     * mixing one stored end with one default end. */
    if (s->soil_wet_mv < SOIL_MV_MIN || s->soil_wet_mv >= s->soil_dry_mv ||
        s->soil_dry_mv > SOIL_MV_MAX) {
        ESP_LOGW(TAG, "soil calibration dry %" PRId32 " / wet %" PRId32 " mV is not a "
                      "valid pair, using config.h", s->soil_dry_mv, s->soil_wet_mv);
        s->soil_dry_mv = SOIL_CALIBRATION_DRY_MV;
        s->soil_wet_mv = SOIL_CALIBRATION_WET_MV;
        src_dry = src_wet = SRC_CONFIG;
    }
    if (s->battery_empty_mv < APP_BATTERY_MV_MIN ||
        s->battery_full_mv > APP_BATTERY_MV_MAX ||
        s->battery_empty_mv >= s->battery_full_mv) {
        ESP_LOGW(TAG, "battery calibration %" PRId32 " / %" PRId32
                      " mV is not a valid pair, using config.h",
                 s->battery_empty_mv, s->battery_full_mv);
        s->battery_empty_mv = BATTERY_PERCENT_EMPTY_MV;
        s->battery_full_mv = BATTERY_PERCENT_FULL_MV;
        src_empty = src_full = SRC_CONFIG;
    }

    /* One line per group, so the log answers "why does it do that" in the
     * order the setup page will list the settings. */
    ESP_LOGI(TAG, "generation %" PRIu32 "%s", s->generation,
             have_nvs ? "" : " - nothing saved yet");
    if (s->offline) {
        ESP_LOGI(TAG, "network: offline, no radio (%s)", src_offline);
    } else {
        ESP_LOGI(TAG, "network: wifi \"%s\" (%s), password %s (%s)", s->wifi_ssid, src_ssid,
                 set_or_empty(s->wifi_password), src_wifi_pw);
        ESP_LOGI(TAG, "         broker %s (%s), user %s (%s), password %s (%s)",
                 s->mqtt_uri, src_uri, set_or_empty(s->mqtt_username), src_user,
                 set_or_empty(s->mqtt_password), src_mqtt_pw);
    }
    ESP_LOGI(TAG, "name \"%s\" (%s) | soil temperature %s (%s), air %s (%s) | "
                  "screen: climate %s (%s), battery runtime %s (%s)",
             s->device_name, src_name, s->soil_temperature ? "on" : "off", src_soil_t,
             s->air ? "on" : "off", src_air, s->screen_climate ? "on" : "off", src_screen,
             s->screen_battery_runtime ? "on" : "off", src_batt);
    ESP_LOGI(TAG, "every %" PRIu32 " s (%s), publish every %" PRIu32 " (%s), deep sleep %s (%s) "
                  "| battery %" PRIu32
                  " mAh (%s) | soil dry %" PRId32 " mV (%s), wet %" PRId32 " mV (%s)",
             s->interval_s, src_interval, s->publish_every, src_publish,
             s->deep_sleep ? "on" : "off", src_sleep, s->battery_mah,
             src_battery, s->soil_dry_mv, src_dry, s->soil_wet_mv, src_wet);
    ESP_LOGI(TAG, "battery 0%% %" PRId32 " mV (%s), 100%% %" PRId32 " mV (%s)",
             s->battery_empty_mv, src_empty, s->battery_full_mv, src_full);
    if (!app_settings_is_configured()) {
        ESP_LOGW(TAG, "not configured: no WiFi network and no offline choice - "
                      "setup mode starts on reset, the normal cycle runs without the radio");
    }
}

const app_settings_t *app_settings(void)
{
    return &s_settings;
}

bool app_settings_is_configured(void)
{
    return s_settings.offline ||
           (s_settings.wifi_ssid[0] != '\0' && s_settings.mqtt_uri[0] != '\0');
}

bool app_settings_use_network(void)
{
    return !s_settings.offline && app_settings_is_configured();
}

uint32_t app_settings_charge_current_ma(void)
{
    if (!s_settings.battery_confirmed) {
        return CHARGE_CURRENT_UNCONFIRMED_MA;
    }
    const uint32_t ma = s_settings.battery_mah * BATTERY_CHARGE_RATE_PERCENT / 100;
    return ma > CHARGE_CURRENT_MAX_MA ? CHARGE_CURRENT_MAX_MA : ma;
}

esp_err_t app_settings_save(const app_settings_t *settings)
{
    ESP_RETURN_ON_FALSE(settings != NULL, ESP_ERR_INVALID_ARG, TAG, "settings is NULL");
    const char *bad = app_settings_invalid_field(settings);
    ESP_RETURN_ON_FALSE(bad == NULL, ESP_ERR_INVALID_ARG, TAG, "%s out of range", bad);

    nvs_handle_t nvs = 0;
    ESP_RETURN_ON_ERROR(nvs_open(NAMESPACE, NVS_READWRITE, &nvs), TAG, "nvs open");

    /* Every key, every time - including empty strings. A key that is absent
     * falls back to secrets.h on load, so a saved "anonymous" MQTT user has to
     * be stored as "" rather than left out, or a development build would
     * quietly fill it back in. */
    esp_err_t err = ESP_OK;
    uint32_t generation = 0;
    nvs_get_u32(nvs, KEY_GENERATION, &generation);
#define SAVE(call)          \
    do {                    \
        if (err == ESP_OK) { \
            err = (call);   \
        }                   \
    } while (0)
    SAVE(nvs_set_u8(nvs, KEY_OFFLINE, settings->offline));
    SAVE(nvs_set_str(nvs, KEY_WIFI_SSID, settings->wifi_ssid));
    SAVE(nvs_set_str(nvs, KEY_WIFI_PW, settings->wifi_password));
    SAVE(nvs_set_str(nvs, KEY_MQTT_URI, settings->mqtt_uri));
    SAVE(nvs_set_str(nvs, KEY_MQTT_USER, settings->mqtt_username));
    SAVE(nvs_set_str(nvs, KEY_MQTT_PW, settings->mqtt_password));
    SAVE(nvs_set_str(nvs, KEY_NAME, settings->device_name));
    SAVE(nvs_set_u8(nvs, KEY_SOIL_TEMP, settings->soil_temperature));
    SAVE(nvs_set_u8(nvs, KEY_AIR, settings->air));
    SAVE(nvs_set_u8(nvs, KEY_SCREEN_CLIM, settings->screen_climate));
    SAVE(nvs_set_u8(nvs, KEY_SCREEN_BATT, settings->screen_battery_runtime));
    SAVE(nvs_set_u32(nvs, KEY_LED_MODE, settings->led_mode));
    SAVE(nvs_set_u32(nvs, KEY_LED_BRIGHT, settings->led_brightness));
    SAVE(nvs_set_u32(nvs, KEY_INTERVAL, settings->interval_s));
    SAVE(nvs_set_u32(nvs, KEY_PUBLISH, settings->publish_every));
    SAVE(nvs_set_u8(nvs, KEY_DEEP_SLEEP, settings->deep_sleep));
    SAVE(nvs_set_u32(nvs, KEY_BATTERY, settings->battery_mah));
    SAVE(nvs_set_i32(nvs, KEY_BATT_EMPTY, settings->battery_empty_mv));
    SAVE(nvs_set_i32(nvs, KEY_BATT_FULL, settings->battery_full_mv));
    SAVE(nvs_set_i32(nvs, KEY_SOIL_DRY, settings->soil_dry_mv));
    SAVE(nvs_set_i32(nvs, KEY_SOIL_WET, settings->soil_wet_mv));
    SAVE(nvs_set_u32(nvs, KEY_GENERATION, generation + 1));
    if (err == ESP_OK) {
        /* Retire the setup password. NOT_FOUND is fine: it was never made. */
        const esp_err_t erase = nvs_erase_key(nvs, KEY_SETUP_PW);
        if (erase != ESP_ERR_NVS_NOT_FOUND) {
            err = erase;
        }
    }
    /* Last: until the commit, nothing above is guaranteed to be on flash, and
     * a cell pulled half way leaves the old settings standing (§8.5). */
    SAVE(nvs_commit(nvs));
#undef SAVE
    nvs_close(nvs);

    ESP_RETURN_ON_ERROR(err, TAG, "writing the settings failed");
    ESP_LOGI(TAG, "saved, generation %" PRIu32, generation + 1);
    return ESP_OK;
}

esp_err_t app_settings_factory_reset(void)
{
    nvs_handle_t nvs = 0;
    const esp_err_t open_err = nvs_open(NAMESPACE, NVS_READWRITE, &nvs);
    if (open_err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK; // nothing was ever saved
    }
    ESP_RETURN_ON_ERROR(open_err, TAG, "nvs open");
    esp_err_t err = nvs_erase_all(nvs);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    ESP_RETURN_ON_ERROR(err, TAG, "erasing the settings failed");
    ESP_LOGW(TAG, "factory reset: all settings erased");
    return ESP_OK;
}

/* No 0/O, 1/l/I: the password is read off an e-paper screen and typed by hand
 * when a camera does not read the QR code. 56 symbols, 10 of them: ~58 bits,
 * plenty for an access point that runs ten minutes at a time. */
static const char PW_ALPHABET[] = "abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";

void app_settings_setup_password(char *out)
{
    nvs_handle_t nvs = 0;
    const esp_err_t open_err = nvs_open(NAMESPACE, NVS_READWRITE, &nvs);
    if (open_err == ESP_OK) {
        size_t size = APP_SETTINGS_SETUP_PW_LEN;
        if (nvs_get_str(nvs, KEY_SETUP_PW, out, &size) == ESP_OK &&
            strlen(out) == APP_SETTINGS_SETUP_PW_LEN - 1) {
            nvs_close(nvs);
            return;
        }
    }

    /* esp_random() is a true RNG only while the radio or the bootloader's
     * entropy source runs. The caller (app_setup.c) switches the entropy
     * source on around this call, which is what makes it fit for a password. */
    for (size_t i = 0; i < APP_SETTINGS_SETUP_PW_LEN - 1; i++) {
        out[i] = PW_ALPHABET[esp_random() % (sizeof(PW_ALPHABET) - 1)];
    }
    out[APP_SETTINGS_SETUP_PW_LEN - 1] = '\0';

    if (open_err == ESP_OK) {
        esp_err_t err = nvs_set_str(nvs, KEY_SETUP_PW, out);
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "new setup password generated and stored");
            return;
        }
        ESP_LOGW(TAG, "setup password not stored (%s) - valid for this session only",
                 esp_err_to_name(err));
    } else {
        ESP_LOGW(TAG, "NVS not writable (%s) - setup password valid for this session only",
                 esp_err_to_name(open_err));
    }
}
