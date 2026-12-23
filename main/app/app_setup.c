#include "app_setup.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bootloader_random.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "app_display.h"
#include "app_setup_button.h"
#include "app_settings.h"
#include "config.h"
#include "soil.h"

static const char *TAG = "app_setup";

/* After "saved" has gone out to the phone, before the access point goes down:
 * without the pause the phone sees the connection drop instead of the page. */
#define SAVED_PAGE_GRACE_MS 1500

/* One phone at a time is the use case; two leaves room for the phone that
 * joined first and was then put down. */
/* Non-empty = use this fixed access point password instead of the per-device
 * one, to tell "the phone cannot join" apart from "the password was typed
 * wrong". WPA2 needs 8 to 63 characters. Must be "" for anything that leaves
 * the bench: a fixed password is the same on every device. */
#define APP_DEBUG_SETUP_PASSWORD ""

#define AP_MAX_CONNECTIONS 2
#define AP_CHANNEL 1

/* The form is small; anything larger than this is not from our page. */
#define MAX_BODY_LEN 2048

#define SAVED_BIT BIT0
#define JOINED_BIT BIT1 // a phone joined the access point
#define STA_UP_BIT BIT2   // joined the configured network and got an address
#define STA_FAIL_BIT BIT3 // gave up joining it
#define CANCEL_BIT BIT4
#define OPENED_BIT BIT5 // the page was requested: the session gets its full time
#define K2_POLL_MS 20
#define K2_TASK_STACK 2048

/* The configured network is tried before the access point is opened. */
#define STA_CONNECT_TIMEOUT_MS 20000
#define STA_CONNECT_ATTEMPTS 3

/* What the second screen points at. A QR code of a URL opens the browser from
 * the camera app, which saves typing an address on a phone - and typing it
 * wrong, or getting "https://" put in front of it. */
#define SETUP_AP_IP "192.168.4.1"
#define SETUP_PAGE_URL "http://" SETUP_AP_IP "/"

static EventGroupHandle_t s_events;

/* K2 may still be held from the gesture that entered setup. Require a stable
 * release before accepting a new press, including during a panel refresh. */
static void cancel_button_task(void *arg)
{
    setup_button_t button = {0};
    for (;;) {
        const bool down = gpio_get_level(PIN_USER_BUTTON) == 0;
        if (setup_button_update(&button, down)) {
            ESP_LOGI(TAG, "K2 pressed - cancelling setup");
            xEventGroupSetBits(s_events, CANCEL_BIT);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(K2_POLL_MS));
    }
    /* The owner deletes the task after the session and HTTP handlers stop. */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* ---------------------------------------------------------------------------
 * Small text helpers
 * --------------------------------------------------------------------------- */

/* application/x-www-form-urlencoded: '+' is a space, %XX a byte. In place. */
static void url_decode(char *s)
{
    char *out = s;
    for (const char *in = s; *in != '\0'; in++) {
        if (*in == '+') {
            *out++ = ' ';
        } else if (*in == '%' && isxdigit((unsigned char)in[1]) &&
                   isxdigit((unsigned char)in[2])) {
            const char hex[3] = {in[1], in[2], '\0'};
            *out++ = (char)strtol(hex, NULL, 16);
            in += 2;
        } else {
            *out++ = *in;
        }
    }
    *out = '\0';
}

/* Sends a string as part of a chunked response. */
static esp_err_t send_chunk(httpd_req_t *req, const char *s)
{
    return httpd_resp_sendstr_chunk(req, s);
}

static esp_err_t sendf(httpd_req_t *req, const char *fmt, ...)
{
    // One input element with its label and the password-manager opt-outs is
    // close to 300 bytes. A truncated element would break the page silently,
    // so truncation is logged rather than sent.
    char buf[512];
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        ESP_LOGE(TAG, "page element longer than %u bytes", (unsigned)sizeof(buf));
        return ESP_ERR_INVALID_SIZE;
    }
    return send_chunk(req, buf);
}

/* Every value that came from a user goes through here before it lands in the
 * page: an SSID can legally contain '"' and '<'. */
static esp_err_t send_escaped(httpd_req_t *req, const char *s)
{
    char buf[128];
    size_t at = 0;
    for (; *s != '\0'; s++) {
        const char *rep = NULL;
        switch (*s) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        default: break;
        }
        const size_t need = rep != NULL ? strlen(rep) : 1;
        if (at + need >= sizeof(buf)) {
            buf[at] = '\0';
            ESP_RETURN_ON_ERROR(send_chunk(req, buf), TAG, "send");
            at = 0;
        }
        if (rep != NULL) {
            memcpy(buf + at, rep, need);
        } else {
            buf[at] = *s;
        }
        at += need;
    }
    buf[at] = '\0';
    return at == 0 ? ESP_OK : send_chunk(req, buf);
}

/* "mqtt://host:1883" -> host, port. The stored form is the URI esp-mqtt takes;
 * the page asks for the two parts a person actually knows. */
static void split_uri(const char *uri, char *host, size_t host_len, unsigned *port)
{
    *port = 1883;
    host[0] = '\0';
    const char *rest = strncmp(uri, "mqtt://", 7) == 0 ? uri + 7 : uri;
    const char *colon = strrchr(rest, ':');
    size_t n = colon != NULL ? (size_t)(colon - rest) : strlen(rest);
    if (n >= host_len) {
        n = host_len - 1;
    }
    memcpy(host, rest, n);
    host[n] = '\0';
    if (colon != NULL) {
        *port = (unsigned)strtoul(colon + 1, NULL, 10);
    }
}

/* What the user reads when a field is refused - the names from
 * app_settings_invalid_field() turned into the labels on the page. */
static const char *field_label(const char *field)
{
    static const struct {
        const char *field;
        const char *label;
    } labels[] = {
        {"wifi_ssid", "WiFi name: required, up to 32 characters"},
        {"wifi_password", "WiFi password: 8 to 63 characters, or empty for an open network"},
        {"mqtt_uri", "MQTT broker: a host is required, port 1-65535"},
        {"device_name", "Device name: 1 to 32 characters"},
        {"interval_s", "Measurement interval: 1 to 60 minutes"},
        {"publish_every", "Publish every: 1 to 12 measurements"},
        {"battery_mah", "Battery capacity: 100 to 2000 mAh"},
        {"battery_calibration", "Battery calibration: 2400-4400 mV, 0% below 100%"},
        {"led", "Status LED: a mode from the list, brightness 1-255"},
        {"soil_calibration", "Soil calibration: dry and wet 0-3300 mV, dry above wet"},
    };
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
        if (strcmp(labels[i].field, field) == 0) {
            return labels[i].label;
        }
    }
    return field;
}

/* ---------------------------------------------------------------------------
 * The page
 * --------------------------------------------------------------------------- */

/* Inline and self-contained: a phone on the device's access point has no
 * internet, so nothing may be fetched from anywhere else (§8.3). */
static const char PAGE_HEAD[] =
    "<!DOCTYPE html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Soil Sensor setup</title><style>"
    "body{font-family:system-ui,sans-serif;max-width:28rem;margin:0 auto;padding:1rem;"
    "color:#222;background:#f6f6f2}"
    "h1{font-size:1.4rem}h2{font-size:1rem;margin:1.4rem 0 .4rem;color:#4a6b2a}"
    "label{display:block;margin:.5rem 0 .15rem;font-size:.9rem}"
    "input[type=text],input[type=password],input[type=number],select{width:100%;"
    "box-sizing:border-box;padding:.55rem;font-size:1rem;border:1px solid #bbb;"
    "border-radius:.4rem;background:#fff}"
    ".live{font-size:2rem;font-weight:600;margin:.4rem 0 .1rem}"
    "button.b2{margin-top:.6rem;padding:.55rem;font-size:1rem;background:#7d8f5a}"
    ".pw{-webkit-text-security:disc}"
    ".row{display:flex;gap:.6rem}.row>div{flex:1}"
    ".check{display:flex;align-items:center;gap:.5rem;margin:.5rem 0}"
    ".check input{width:1.2rem;height:1.2rem}"
    ".err{background:#fde2e1;border:1px solid #d33;padding:.6rem;border-radius:.4rem}"
    ".ok{background:#e3f4d7;border:1px solid #4a6b2a;padding:.6rem;border-radius:.4rem}"
    "button{margin-top:1.4rem;width:100%;padding:.8rem;font-size:1.1rem;border:0;"
    "border-radius:.4rem;background:#4a6b2a;color:#fff}"
    "small{color:#777}"
    "</style></head><body><h1>Soil Sensor setup</h1>";

static esp_err_t send_text_input(httpd_req_t *req, const char *label, const char *name,
                                 const char *value, const char *extra)
{
    // autocomplete=off: the SSID and the MQTT user would otherwise be taken
    // for a login's username and filled along with the passwords below.
    sendf(req,
          "<label for=%s>%s</label><input type=text id=%s name=%s autocomplete=off "
          "data-1p-ignore data-lpignore=true data-bwignore %s value=\"",
          name, label, name, name, extra);
    send_escaped(req, value);
    return send_chunk(req, "\">");
}

/* Stored passwords never go back to the page (§8.4): the field stays empty,
 * and empty on submit means "keep what is stored".
 *
 * Which is exactly what a password manager breaks: it reads two password
 * fields as a login and fills both with the same entry, so a save meant to
 * change nothing overwrites the WiFi and the MQTT password. Opting out with
 * autocomplete=new-password and the managers' data-* attributes was not
 * enough: KeePass on Android, through Android's autofill, still offered to
 * fill both. Every manager recognises a password by type=password, so these
 * are plain text fields that the stylesheet masks (.pw). A browser without
 * -webkit-text-security (older Firefox) shows the text - acceptable on a page
 * only reachable from the device's own access point. Filling one field on
 * purpose, from a manager's own keyboard or by pasting, still works.
 *
 * autocapitalize/autocorrect/spellcheck off because a text field gets the
 * phone keyboard's word handling, which a password field never does. */
static esp_err_t send_password_input(httpd_req_t *req, const char *label, const char *name,
                                     bool is_set)
{
    return sendf(req,
                 "<label for=%s>%s</label><input type=text class=pw id=%s name=%s "
                 "autocomplete=off autocapitalize=off autocorrect=off spellcheck=false "
                 "data-1p-ignore data-lpignore=true data-bwignore data-form-type=other "
                 "placeholder='%s'>",
                 name, label, name, name, is_set ? "unchanged" : "not set");
}

static esp_err_t send_number_input(httpd_req_t *req, const char *label, const char *name,
                                   long value, long min, long max)
{
    return sendf(req,
                 "<label for=%s>%s</label><input type=number id=%s name=%s "
                 "min=%ld max=%ld value=%ld>",
                 name, label, name, name, min, max, value);
}

static esp_err_t send_checkbox(httpd_req_t *req, const char *label, const char *name,
                               bool checked)
{
    return sendf(req, "<div class=check><input type=checkbox id=%s name=%s%s>"
                      "<label for=%s>%s</label></div>",
                 name, name, checked ? " checked" : "", name, label);
}

typedef struct {
    uint32_t value;
    const char *label;
} select_option_t;

/* A value that is none of the options - set by an older page, or by hand -
 * is offered as its own entry, so opening the page and saving it unchanged
 * cannot quietly replace it with the first option. */
static esp_err_t send_select(httpd_req_t *req, const char *label, const char *name,
                             const select_option_t *options, size_t count, uint32_t current)
{
    sendf(req, "<label for=%s>%s</label><select id=%s name=%s>", name, label, name, name);
    bool matched = false;
    for (size_t i = 0; i < count; i++) {
        const bool selected = options[i].value == current;
        matched |= selected;
        sendf(req, "<option value=%" PRIu32 "%s>%s</option>", options[i].value,
              selected ? " selected" : "", options[i].label);
    }
    if (!matched) {
        sendf(req, "<option value=%" PRIu32 " selected>Custom (%" PRIu32 ")</option>", current,
              current);
    }
    return send_chunk(req, "</select>");
}

/* The live probe reading. Polls /soil once a second while the page is open;
 * "Use as dry/wet" copies the last reading into the field, and the percentage
 * shows what the reading would be with the two fields as they stand - the
 * same linear, clamped mapping as soil_read(). Plain ES5 and fetch, nothing
 * loaded from elsewhere (§8.3). */
static const char CALIBRATION_SCRIPT[] =
    "<script>"
    "var mv=null;"
    "function el(i){return document.getElementById(i)}"
    "function pct(){var d=+el('soil_dry').value,w=+el('soil_wet').value;"
    "el('sp').textContent=(mv!=null&&d>w)?Math.round(Math.min(100,Math.max(0,"
    "(d-mv)*100/(d-w))))+' % with the values below':''}"
    "function tick(){fetch('/soil',{cache:'no-store'}).then(function(r){return r.json()})"
    ".then(function(j){mv=j.mv;el('sv').textContent=mv==null?'no reading':"
    "(mv/1000).toFixed(3)+' V';pct()}).catch(function(){el('sv').textContent='offline'})"
    ".then(function(){setTimeout(tick,1000)})}"
    "function use(i){if(mv!=null){el(i).value=mv;pct()}}"
    "el('soil_dry').oninput=pct;el('soil_wet').oninput=pct;tick();"
    "</script>";

/* The whole form, filled from `s`. `stored` is what is in NVS right now - it
 * decides whether a password field says "unchanged" or "not set", which is
 * about what is stored, not about what was just typed. */
static esp_err_t send_form(httpd_req_t *req, const app_settings_t *s,
                           const app_settings_t *stored, const char *error)
{
    httpd_resp_set_type(req, "text/html");
    send_chunk(req, PAGE_HEAD);

    if (error != NULL) {
        send_chunk(req, "<p class=err>Not saved - ");
        send_escaped(req, field_label(error));
        send_chunk(req, "</p>");
    }

    char host[APP_SETTINGS_URI_LEN];
    unsigned port = 1883;
    split_uri(s->mqtt_uri, host, sizeof(host), &port);

    send_chunk(req, "<form method=post action=/save>");

    send_chunk(req, "<h2>Network</h2>");
    send_checkbox(req, "Use without WiFi (display only, longest battery life)", "offline",
                  s->offline);
    send_text_input(req, "WiFi name (2.4 GHz)", "wifi_ssid", s->wifi_ssid,
                    "maxlength=32 autocapitalize=none");
    send_password_input(req, "WiFi password", "wifi_pw", stored->wifi_password[0] != '\0');
    send_chunk(req, "<div class=row><div>");
    send_text_input(req, "MQTT broker", "mqtt_host", host,
                    "autocapitalize=none placeholder='192.168.1.10'");
    send_chunk(req, "</div><div style='flex:0 0 6rem'>");
    send_number_input(req, "Port", "mqtt_port", port, 1, 65535);
    send_chunk(req, "</div></div>");
    send_text_input(req, "MQTT user (empty = anonymous)", "mqtt_user", s->mqtt_username,
                    "maxlength=64 autocapitalize=none");
    send_password_input(req, "MQTT password", "mqtt_pw", stored->mqtt_password[0] != '\0');

    send_chunk(req, "<h2>Device</h2>");
    send_text_input(req, "Name in Home Assistant", "name", s->device_name, "maxlength=32");

    send_chunk(req, "<h2>Measurements</h2>");
    send_chunk(req, "<small>Soil moisture and the battery are always measured.</small>");
    send_checkbox(req, "Soil temperature (spike tip)", "soil_temp", s->soil_temperature);
    send_checkbox(req, "Air temperature and humidity", "air", s->air);
    send_checkbox(req, "Show temperature and humidity on the screen (smaller moisture number)",
                  "screen_climate", s->screen_climate);
    send_checkbox(req, "Show estimated battery runtime on the screen", "screen_batt",
                  s->screen_battery_runtime);

    send_chunk(req, "<h2>Status LED</h2>");
    static const select_option_t led_modes[] = {
        {APP_LED_ALL, "Every state (boot, measuring, charging, warnings)"},
        {APP_LED_WARNINGS, "Warnings only (low battery, fault)"},
        {APP_LED_OFF, "Off"},
    };
    send_select(req, "Show", "led_mode", led_modes, sizeof(led_modes) / sizeof(led_modes[0]),
                s->led_mode);
    static const select_option_t led_levels[] = {
        {4, "Dim"},
        {16, "Normal"},
        {64, "Bright"},
    };
    send_select(req, "Brightness", "led_bright", led_levels,
                sizeof(led_levels) / sizeof(led_levels[0]), s->led_brightness);
    send_chunk(req, "<small>The buttons always light it: green after K3, blue for setup.</small>");

    send_chunk(req, "<h2>Timing</h2>");
    send_number_input(req, "Measure every (minutes)", "interval_min",
                      (long)((s->interval_s + 59) / 60), 1, 60);
    send_number_input(req, "Send to Home Assistant every n-th measurement", "publish_n",
                      (long)s->publish_every, 1, 12);
    send_checkbox(req, "Deep sleep between measurements (untick to stay awake, uses much "
                       "more power)", "deep_sleep", s->deep_sleep);

    send_chunk(req, "<h2>Hardware</h2>");
    send_number_input(req, "Battery capacity (mAh)", "battery_mah", (long)s->battery_mah, 100,
                      2000);

    send_chunk(req, "<h2>Battery level calibration</h2>"
              "<small>Linear voltage estimate; does not change battery protection.</small>"
              "<div class=row><div>");
    send_number_input(req, "0% (mV)", "batt_empty", (long)s->battery_empty_mv,
                      APP_BATTERY_MV_MIN, APP_BATTERY_MV_MAX);
    send_chunk(req, "</div><div>");
    send_number_input(req, "100% (mV)", "batt_full", (long)s->battery_full_mv,
                      APP_BATTERY_MV_MIN, APP_BATTERY_MV_MAX);
    send_chunk(req, "</div></div>");

    send_chunk(req, "<h2>Soil calibration</h2>");
    send_chunk(req, "<div class=live id=sv>&hellip;</div><small id=sp></small>");
    send_chunk(req, "<p><small>Live probe reading. Probe dry, in the air: <b>Use as dry</b>. "
              "Probe in water up to the depth it will sit in the soil, or held in your "
              "hand: <b>Use as wet</b>. Then save.</small></p>");
    send_chunk(req, "<div class=row><div><button type=button class=b2 onclick=\"use('soil_dry')\">"
              "Use as dry</button></div><div><button type=button class=b2 "
              "onclick=\"use('soil_wet')\">Use as wet</button></div></div>");
    send_chunk(req, "<div class=row><div>");
    send_number_input(req, "Dry (mV)", "soil_dry", (long)s->soil_dry_mv, 0, 3300);
    send_chunk(req, "</div><div>");
    send_number_input(req, "Wet (mV)", "soil_wet", (long)s->soil_wet_mv, 0, 3300);
    send_chunk(req, "</div></div>");

    send_chunk(req, "<button type=submit>Save and restart</button></form>");
    send_chunk(req, CALIBRATION_SCRIPT);

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    sendf(req, "<p><small>Firmware %s &middot; MAC %02x:%02x:%02x:%02x:%02x:%02x &middot; "
               "settings saved %" PRIu32 "x</small></p>",
          esp_app_get_description()->version, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
          stored->generation);

    send_chunk(req, "</body></html>");
    return httpd_resp_sendstr_chunk(req, NULL); // end of the chunked response
}

/* ---------------------------------------------------------------------------
 * Handlers
 * --------------------------------------------------------------------------- */

static esp_err_t handle_root(httpd_req_t *req)
{
    ESP_LOGI(TAG, "page requested");
    xEventGroupSetBits(s_events, OPENED_BIT);
    return send_form(req, app_settings(), app_settings(), NULL);
}

/* The probe, read now, for the calibration section: {"mv":2157}, or
 * {"mv":null} if the read failed. The driver was set up by app_run before
 * setup started, and nothing else reads it while the session runs. Not
 * logged - the page asks once a second. */
static esp_err_t handle_soil(httpd_req_t *req)
{
    soil_reading_t reading = {0};
    char json[24];
    if (soil_read(&reading) == ESP_OK) {
        snprintf(json, sizeof(json), "{\"mv\":%d}", reading.millivolts);
    } else {
        strlcpy(json, "{\"mv\":null}", sizeof(json));
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

/* Anything else - a phone's connectivity probe, /favicon.ico, a mistyped path -
 * is sent to the form. Logged, because "does the browser reach the device at
 * all" is the first question when the page does not open. */
static esp_err_t handle_other(httpd_req_t *req)
{
    ESP_LOGI(TAG, "request for %s - redirecting to the form", req->uri);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
}

/* A field from the body, URL-decoded. false if absent - which for a checkbox
 * means "unchecked", and for a text field means the page was not ours. */
static bool get_field(const char *body, const char *key, char *out, size_t len)
{
    if (httpd_query_key_value(body, key, out, len) != ESP_OK) {
        out[0] = '\0';
        return false;
    }
    url_decode(out);
    return true;
}

/* A number field. Not a number at all is reported like out of range - the
 * check that follows names the field either way. */
static bool get_long(const char *body, const char *key, long *out)
{
    char buf[16];
    if (!get_field(body, key, buf, sizeof(buf)) || buf[0] == '\0') {
        return false;
    }
    char *end = NULL;
    const long value = strtol(buf, &end, 10);
    if (end == NULL || *end != '\0') {
        return false;
    }
    *out = value;
    return true;
}

static esp_err_t handle_save(httpd_req_t *req)
{
    static char body[MAX_BODY_LEN + 1];
    if (req->content_len > MAX_BODY_LEN) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "form too large");
        return ESP_FAIL;
    }
    size_t received = 0;
    while (received < req->content_len) {
        const int n = httpd_req_recv(req, body + received, req->content_len - received);
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            return ESP_FAIL;
        }
        received += n;
    }
    body[received] = '\0';

    /* Start from what is in force and overwrite what the form carries, so a
     * field the page does not have (yet) keeps its value instead of being
     * zeroed. */
    const app_settings_t *stored = app_settings();
    static app_settings_t candidate;
    candidate = *stored;

    char value[APP_SETTINGS_URI_LEN];

    candidate.offline = get_field(body, "offline", value, sizeof(value));
    candidate.soil_temperature = get_field(body, "soil_temp", value, sizeof(value));
    candidate.air = get_field(body, "air", value, sizeof(value));
    candidate.screen_climate = get_field(body, "screen_climate", value, sizeof(value));
    candidate.screen_battery_runtime = get_field(body, "screen_batt", value, sizeof(value));
    candidate.deep_sleep = get_field(body, "deep_sleep", value, sizeof(value));

    get_field(body, "wifi_ssid", candidate.wifi_ssid, sizeof(candidate.wifi_ssid));
    if (get_field(body, "wifi_pw", value, sizeof(value)) && value[0] != '\0') {
        strlcpy(candidate.wifi_password, value, sizeof(candidate.wifi_password));
    }
    get_field(body, "mqtt_user", candidate.mqtt_username, sizeof(candidate.mqtt_username));
    if (get_field(body, "mqtt_pw", value, sizeof(value)) && value[0] != '\0') {
        strlcpy(candidate.mqtt_password, value, sizeof(candidate.mqtt_password));
    }
    get_field(body, "name", candidate.device_name, sizeof(candidate.device_name));

    const char *bad = NULL;

    char host[APP_SETTINGS_URI_LEN - 16];
    long port = 0;
    get_field(body, "mqtt_host", host, sizeof(host));
    if (host[0] == '\0') {
        candidate.mqtt_uri[0] = '\0'; // refused below unless offline
    } else if (!get_long(body, "mqtt_port", &port) || port < 1 || port > 65535 ||
               strchr(host, ':') != NULL || strchr(host, '/') != NULL) {
        bad = "mqtt_uri";
    } else {
        snprintf(candidate.mqtt_uri, sizeof(candidate.mqtt_uri), "mqtt://%s:%ld", host, port);
    }

    long number = 0;
    if (bad == NULL) {
        if (!get_long(body, "interval_min", &number) || number < 1 || number > 60) {
            bad = "interval_s";
        } else {
            candidate.interval_s = (uint32_t)number * 60;
        }
    }
    if (bad == NULL) {
        if (!get_long(body, "publish_n", &number) || number < 1) {
            bad = "publish_every";
        } else {
            candidate.publish_every = (uint32_t)number;
        }
    }
    if (bad == NULL) {
        if (!get_long(body, "battery_mah", &number) || number < 0) {
            bad = "battery_mah";
        } else {
            candidate.battery_mah = (uint32_t)number;
        }
    }
    if (bad == NULL) {
        long full = 0;
        if (!get_long(body, "batt_empty", &number) ||
            !get_long(body, "batt_full", &full) ||
            number < APP_BATTERY_MV_MIN || number > APP_BATTERY_MV_MAX ||
            full < APP_BATTERY_MV_MIN || full > APP_BATTERY_MV_MAX) {
            bad = "battery_calibration";
        } else {
            candidate.battery_empty_mv = (int32_t)number;
            candidate.battery_full_mv = (int32_t)full;
        }
    }
    if (bad == NULL) {
        long brightness = 0;
        if (!get_long(body, "led_mode", &number) || number < 0 ||
            !get_long(body, "led_bright", &brightness) || brightness < 0) {
            bad = "led"; // the range itself is app_settings_invalid_field()'s
        } else {
            candidate.led_mode = (uint32_t)number;
            candidate.led_brightness = (uint32_t)brightness;
        }
    }
    if (bad == NULL) {
        long wet = 0;
        if (!get_long(body, "soil_dry", &number) || !get_long(body, "soil_wet", &wet)) {
            bad = "soil_calibration";
        } else {
            candidate.soil_dry_mv = (int32_t)number;
            candidate.soil_wet_mv = (int32_t)wet;
        }
    }
    if (bad == NULL) {
        bad = app_settings_invalid_field(&candidate);
    }
    if (bad != NULL) {
        ESP_LOGW(TAG, "form refused: %s", bad);
        return send_form(req, &candidate, stored, bad);
    }

    if (xEventGroupGetBits(s_events) & CANCEL_BIT) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "Setup was cancelled; settings were not saved.");
    }
    const esp_err_t err = app_settings_save(&candidate);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "saving failed");
        return ESP_FAIL;
    }
    xEventGroupSetBits(s_events, SAVED_BIT);

    httpd_resp_set_type(req, "text/html");
    send_chunk(req, PAGE_HEAD);
    send_chunk(req, "<p class=ok>Saved. The sensor restarts now and uses the new settings.</p>");
    if (candidate.offline) {
        send_chunk(req, "<p>It runs without WiFi from now on.</p>");
    } else {
        send_chunk(req, "<p>It joins <b>");
        send_escaped(req, candidate.wifi_ssid);
        send_chunk(req, "</b> and appears in Home Assistant with its next measurement.</p>");
    }
    send_chunk(req, "<p><small>To change settings later: press K3, then hold K2 for 3 s."
              "</small></p></body></html>");
    httpd_resp_sendstr_chunk(req, NULL);

    return ESP_OK;
}

/* ---------------------------------------------------------------------------
 * Access point and server
 * --------------------------------------------------------------------------- */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *event = data;
        ESP_LOGI(TAG, "phone joined (" MACSTR ") - open http://192.168.4.1",
                 MAC2STR(event->mac));
        xEventGroupSetBits(s_events, JOINED_BIT);
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        /* The reason tells a wrong password (a handshake timeout, 15 or 204)
         * from a phone that gave up on its own (8, leaving). */
        const wifi_event_ap_stadisconnected_t *event = data;
        ESP_LOGI(TAG, "phone left (reason %u)", event->reason);
    } else if (id == WIFI_EVENT_AP_START) {
        ESP_LOGI(TAG, "access point up");
    }
}

static int s_sta_attempts;
static char *s_sta_ip;
static size_t s_sta_ip_len;

static void sta_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (++s_sta_attempts < STA_CONNECT_ATTEMPTS) {
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_events, STA_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        snprintf(s_sta_ip, s_sta_ip_len, IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_events, STA_UP_BIT);
    }
}

/* Appends `s` with the characters the WiFi QR format reserves - \ ; , : " -
 * backslash-escaped. Neither the SSID nor the generated password contains
 * one today, but the debug password is free text. */
static size_t append_qr_escaped(char *out, size_t len, size_t at, const char *s)
{
    for (; *s != '\0' && at + 2 < len; s++) {
        if (strchr("\\;,:\"", *s) != NULL) {
            out[at++] = '\\';
        }
        out[at++] = *s;
    }
    out[at] = '\0';
    return at;
}

/* The de-facto standard WiFi QR payload that iOS and Android cameras both
 * offer to join: WIFI:T:WPA;S:<ssid>;P:<password>;; */
static void build_wifi_qr(char *out, size_t len, const char *ssid, const char *password)
{
    size_t at = strlcpy(out, "WIFI:T:WPA;S:", len);
    at = append_qr_escaped(out, len, at, ssid);
    at += strlcpy(out + at, ";P:", len - at);
    at = append_qr_escaped(out, len, at, password);
    strlcpy(out + at, ";;", len - at);
}

/* Joining the configured network instead of opening an access point. Returns
 * ESP_OK with the address in `ip`, or an error with the radio shut down again
 * so the access point can take over. */
static esp_err_t start_station(const char *ssid, const char *password, char *ip, size_t ip_len)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init");
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(netif != NULL, ESP_FAIL, TAG, "STA netif");

    s_sta_attempts = 0;
    xEventGroupClearBits(s_events, STA_UP_BIT | STA_FAIL_BIT);
    esp_event_handler_instance_t wifi_handler = NULL;
    esp_event_handler_instance_t ip_handler = NULL;
    bool wifi_inited = false;

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_config);
    if (err != ESP_OK) {
        goto fail;
    }
    wifi_inited = true;
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, sta_event_handler,
                                              NULL, &wifi_handler);
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                  sta_event_handler, ip, &ip_handler);
    }
    if (err != ESP_OK) {
        goto fail;
    }

    wifi_config_t config = {
        .sta = {
            .threshold.authmode = password[0] != '\0' ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
        },
    };
    strlcpy((char *)config.sta.ssid, ssid, sizeof(config.sta.ssid));
    strlcpy((char *)config.sta.password, password, sizeof(config.sta.password));
    s_sta_ip = ip;
    s_sta_ip_len = ip_len;
    ip[0] = '\0';

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, &config);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        goto fail;
    }

    const EventBits_t bits = xEventGroupWaitBits(s_events, STA_UP_BIT | STA_FAIL_BIT | CANCEL_BIT,
                                                 pdFALSE, pdFALSE,
                                                 pdMS_TO_TICKS(STA_CONNECT_TIMEOUT_MS));
    if (!(bits & CANCEL_BIT) && (bits & STA_UP_BIT)) {
        return ESP_OK;
    }
    err = (bits & CANCEL_BIT) ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;

fail:
    if (ip_handler != NULL) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_handler);
    }
    if (wifi_handler != NULL) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler);
    }
    esp_wifi_stop();
    if (wifi_inited) {
        esp_wifi_deinit();
    }
    esp_netif_destroy_default_wifi(netif);
    return err;
}

static esp_err_t start_access_point(const char *ssid, const char *password)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init");
    const esp_err_t loop_err = esp_event_loop_create_default();
    ESP_RETURN_ON_FALSE(loop_err == ESP_OK || loop_err == ESP_ERR_INVALID_STATE, loop_err, TAG,
                        "event loop");
    ESP_RETURN_ON_FALSE(esp_netif_create_default_wifi_ap() != NULL, ESP_FAIL, TAG,
                        "AP netif");

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_config), TAG, "wifi init");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                            wifi_event_handler, NULL, NULL),
                        TAG, "wifi handler");

    wifi_config_t config = {
        .ap = {
            .channel = AP_CHANNEL,
            .max_connection = AP_MAX_CONNECTIONS,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    strlcpy((char *)config.ap.ssid, ssid, sizeof(config.ap.ssid));
    config.ap.ssid_len = strlen(ssid);
    strlcpy((char *)config.ap.password, password, sizeof(config.ap.password));

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "set mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &config), TAG, "set config");
    return esp_wifi_start();
}

static httpd_handle_t start_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    /* The handlers build the page and parse the form on this task's stack. */
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    // The catch-all below is a wildcard pattern; registered last, so "/" and
    // "/save" match first.
    config.uri_match_fn = httpd_uri_match_wildcard;

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) != ESP_OK) {
        return NULL;
    }
    const httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = handle_root};
    const httpd_uri_t save = {.uri = "/save", .method = HTTP_POST, .handler = handle_save};
    const httpd_uri_t soil = {.uri = "/soil", .method = HTTP_GET, .handler = handle_soil};
    const httpd_uri_t other = {.uri = "/*", .method = HTTP_GET, .handler = handle_other};
    httpd_register_uri_handler(server, &root);
    httpd_register_uri_handler(server, &save);
    httpd_register_uri_handler(server, &soil);
    httpd_register_uri_handler(server, &other);
    ESP_LOGI(TAG, "HTTP server listening on port %d", config.server_port);
    return server;
}

static app_setup_result_t run_setup_session(uint32_t unopened_ms)
{
    /* The same suffix as the MQTT device id (app_net.c), so the access point,
     * the Home Assistant device and the label on a board can be matched. */
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char ssid[32];
    snprintf(ssid, sizeof(ssid), "SoilSensor-%02x%02x%02x", mac[3], mac[4], mac[5]);

    /* esp_random() is a true RNG only while the radio or the bootloader's
     * entropy source runs, and the radio is not up yet - so the entropy source
     * is switched on for the one call that may generate the password. It has
     * to be off again before the WiFi driver starts; the two share the ADC. */
    char password[64];
    if (APP_DEBUG_SETUP_PASSWORD[0] != '\0') {
        strlcpy(password, APP_DEBUG_SETUP_PASSWORD, sizeof(password));
        ESP_LOGW(TAG, "APP_DEBUG_SETUP_PASSWORD is set - fixed password, not the device's own");
    } else {
        bootloader_random_enable();
        app_settings_setup_password(password);
        bootloader_random_disable();
    }

    /* A network that is configured and in range wins over the access point:
     * the page is then served on the home network, at the address the screen
     * shows. */
    char sta_ip[16] = "";
    bool station = false;
    const app_settings_t *current = app_settings();
    if (current->wifi_ssid[0] != '\0') {
        ESP_LOGI(TAG, "trying WiFi \"%s\" before opening the access point", current->wifi_ssid);
        const esp_err_t sta_err =
            start_station(current->wifi_ssid, current->wifi_password, sta_ip, sizeof(sta_ip));
        if (xEventGroupGetBits(s_events) & CANCEL_BIT) {
            if (sta_err == ESP_OK) {
                esp_wifi_stop();
            }
            return APP_SETUP_CANCELLED;
        }
        station = sta_err == ESP_OK;
        if (!station) {
            ESP_LOGW(TAG, "could not join \"%s\" (%s) - opening the access point",
                     current->wifi_ssid, esp_err_to_name(sta_err));
        }
    }

    if (!station) {
        if (xEventGroupGetBits(s_events) & CANCEL_BIT) {
            return APP_SETUP_CANCELLED;
        }
        if (start_access_point(ssid, password) != ESP_OK) {
            ESP_LOGE(TAG, "access point did not start");
            return APP_SETUP_FAILED;
        }
    }
    if (xEventGroupGetBits(s_events) & CANCEL_BIT) {
        esp_wifi_stop();
        return APP_SETUP_CANCELLED;
    }

    httpd_handle_t server = start_server();
    if (server == NULL) {
        ESP_LOGE(TAG, "HTTP server did not start");
        esp_wifi_stop();
        return APP_SETUP_FAILED;
    }

    bool url_shown = false;
    if (station) {
        char url[40];
        snprintf(url, sizeof(url), "http://%s/", sta_ip);
        ESP_LOGW(TAG, "SETUP MODE: on WiFi \"%s\", open %s within %" PRIu32 " s",
                 current->wifi_ssid, url, unopened_ms / 1000);
        app_display_show_setup(url, sta_ip);
        url_shown = true;
    } else {
        /* Printed on purpose: this is the password the screen shows anyone
         * standing in front of the device, and the log is the fallback when the
         * panel fails. */
        ESP_LOGW(TAG, "SETUP MODE: join WiFi \"%s\", password \"%s\", open http://192.168.4.1 "
                      "within %" PRIu32 " s", ssid, password, unopened_ms / 1000);

        /* Drawn after the access point is up, not before: a full-colour refresh
         * takes many seconds, and someone who already knows the
         * password should not have to wait for it. A failed screen is logged and
         * not fatal - the password is in the log, and the session still runs. */
        // Worst case 161: prefix 13, SSID 17, ";P:" 3, a 63-char password with
        // every character escaped 126, ";;" 2 - so nothing is ever cut.
        char qr_text[192];
        build_wifi_qr(qr_text, sizeof(qr_text), ssid, password);
        app_display_show_setup(qr_text, SETUP_AP_IP);
    }

    /* Two screens, one way: the WiFi code until the first phone joins, then
     * the page's URL. Never back - the phone that joined has the network saved
     * now, and every switch is another 21-second refresh. A join during the
     * first refresh is not lost: the bit stays set until it is looked at. */
    /* The clock starts once the screen is drawn: a 21-second colour refresh
     * must not eat a one-minute session. */
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(unopened_ms);
    bool opened = false;
    bool saved = false;
    for (;;) {
        const TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0) {
            break;
        }
        /* The bits are not cleared on exit, so each one is waited for only
         * until it has been acted on - otherwise the wait returns at once. */
        const EventBits_t wait_for = SAVED_BIT | CANCEL_BIT | (url_shown ? 0 : JOINED_BIT) |
                                     (opened ? 0 : OPENED_BIT);
        const EventBits_t bits =
            xEventGroupWaitBits(s_events, wait_for, pdFALSE, pdFALSE, deadline - now);
        if (bits & SAVED_BIT) {
            saved = true;
            break;
        }
        if (bits & CANCEL_BIT) {
            break;
        }
        if (!opened && (bits & OPENED_BIT)) {
            opened = true;
            deadline = xTaskGetTickCount() + pdMS_TO_TICKS(APP_SETUP_SESSION_MS);
            if (unopened_ms < APP_SETUP_SESSION_MS) {
                ESP_LOGI(TAG, "page opened - session extended to %d min",
                         APP_SETUP_SESSION_MS / 60000);
            }
        }
        if (!url_shown && (bits & JOINED_BIT)) {
            url_shown = true;
            ESP_LOGI(TAG, "showing the setup page's QR code");
            app_display_show_setup(SETUP_PAGE_URL, SETUP_AP_IP);
        }
    }
    if (saved) {
        vTaskDelay(pdMS_TO_TICKS(SAVED_PAGE_GRACE_MS));
    }

    httpd_stop(server);
    esp_wifi_stop();
    /* A save already being handled may finish while cancellation stops the
     * server. Report that committed save, never claim it was discarded. */
    const EventBits_t final_bits = xEventGroupGetBits(s_events);
    if (saved || (final_bits & SAVED_BIT)) {
        return APP_SETUP_SAVED;
    }
    if (final_bits & CANCEL_BIT) {
        return APP_SETUP_CANCELLED;
    }
    if (opened) {
        ESP_LOGW(TAG, "no settings saved within %d min - nothing changed",
                 APP_SETUP_SESSION_MS / 60000);
    } else {
        ESP_LOGW(TAG, "page not opened within %" PRIu32 " s - nothing changed",
                 unopened_ms / 1000);
    }
    return APP_SETUP_TIMED_OUT;
}

app_setup_result_t app_setup_run(uint32_t unopened_ms)
{
    s_events = xEventGroupCreate();
    if (s_events == NULL) {
        ESP_LOGE(TAG, "could not create setup event group");
        return APP_SETUP_FAILED;
    }
    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << PIN_USER_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    const esp_err_t err = gpio_config(&button);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "could not configure K2: %s", esp_err_to_name(err));
        vEventGroupDelete(s_events);
        return APP_SETUP_FAILED;
    }
    TaskHandle_t button_task = NULL;
    if (xTaskCreate(cancel_button_task, "setup_k2", K2_TASK_STACK, NULL, 3,
                    &button_task) != pdPASS) {
        ESP_LOGE(TAG, "could not start K2 monitor");
        vEventGroupDelete(s_events);
        return APP_SETUP_FAILED;
    }
    const app_setup_result_t result = run_setup_session(unopened_ms);
    if (gpio_get_level(PIN_USER_BUTTON) == 0) {
        ESP_LOGI(TAG, "release K2 before restarting");
        unsigned released = 0;
        while (released < SETUP_BUTTON_STABLE_POLLS) {
            released = gpio_get_level(PIN_USER_BUTTON) == 0 ? 0 : released + 1;
            vTaskDelay(pdMS_TO_TICKS(K2_POLL_MS));
        }
    }
    vTaskDelete(button_task);
    return result;
}
