#include "app_display.h"

#include "app_battery.h"
#include "app_screen.h"
#include "app_settings.h"
#include "config.h"
#include "eink.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "app_display";

/* The battery is drawn as a coarse icon, so comparing raw millivolts would
 * report a change on every reading and refresh the panel for a picture that is
 * pixel for pixel identical. 50 mV is a pixel or two of fill and coarse enough
 * that ADC noise does not trigger a 21-second refresh.
 *
 * Measured as distance from what is on the glass, not as mv / 50 buckets: a
 * cell resting near a bucket edge (3849 / 3851 mV) would flip bucket on every
 * other reading and redraw an unchanged icon each reporting cycle. */
#define BATTERY_REDRAW_STEP_MV 50

/* The climate row shows whole numbers, but redrawing whenever the rounded
 * value flips would redraw a room sitting at 21.5 degrees on every other
 * wake. So a value has to move this far from what is on the glass first:
 * a degree, or three points of humidity - which the AHT20's own accuracy
 * (±2 %RH) could not resolve more finely anyway. */
#define TEMP_REDRAW_STEP_CENTI 100
#define RH_REDRAW_STEP_CENTI 300

/* What the glass is currently showing, in the terms that decide the picture. */
typedef struct {
    int soil_percent;
    int soil_level;     // which colour band the percentage falls in
    int battery_mv;     // -1 when the reading failed
    int battery_runtime;
    bool charging;
    bool battery_low;
    bool has_soil_temp;
    int32_t soil_temp_centi_c;
    bool has_air;
    int32_t air_temp_centi_c;
    int32_t air_rh_centi_pct;
} shown_state_t;

/* Both survive deep sleep, and that is the difference between a device that
 * refreshes when the reading changes and one that spends 21 seconds redrawing
 * the same picture on every single wake. RAM is cleared between cycles; RTC
 * memory is not. */
static RTC_DATA_ATTR bool s_have_frame;
static RTC_DATA_ATTR shown_state_t s_shown;

/* The colour band, so that crossing a threshold redraws even when the
 * percentage moved by less than the step below. Same thresholds app_screen
 * draws with; kept as a number rather than the component's enum so this file
 * does not have to care what the panel can show. */
static int soil_level_of(int soil_percent)
{
    if (soil_percent < 0) {
        return 0;
    }
    if (soil_percent <= SOIL_ALERT_PERCENT) {
        return 1;
    }
    if (soil_percent <= SOIL_WARN_PERCENT) {
        return 2;
    }
    return 3;
}

static shown_state_t state_of(const app_sample_t *sample, bool battery_low)
{
    return (shown_state_t){
        .soil_percent = sample->soil_percent,
        .soil_level = soil_level_of(sample->soil_percent),
        .battery_mv = sample->battery_mv,
        .battery_runtime = app_settings()->screen_battery_runtime && sample->has_battery_runtime
                               ? app_battery_runtime_display_key(sample->battery_runtime_hours)
                               : -1,
        .charging = sample->charging,
        .battery_low = battery_low,
        .has_soil_temp = sample->has_soil_temp,
        .soil_temp_centi_c = sample->soil_temp_centi_c,
        .has_air = sample->has_air,
        .air_temp_centi_c = sample->air_temp_centi_c,
        .air_rh_centi_pct = sample->air_rh_centi_pct,
    };
}

static bool moved(int32_t a, int32_t b, int32_t step)
{
    return (a > b ? a - b : b - a) >= step;
}

/* A sensor appearing or disappearing - switched in setup, or failing - always
 * redraws: dashes and a number are not a small difference. */
static bool climate_differs(const shown_state_t *a, const shown_state_t *b)
{
    if (a->has_soil_temp != b->has_soil_temp || a->has_air != b->has_air) {
        return true;
    }
    if (a->has_soil_temp &&
        moved(a->soil_temp_centi_c, b->soil_temp_centi_c, TEMP_REDRAW_STEP_CENTI)) {
        return true;
    }
    return a->has_air &&
           (moved(a->air_temp_centi_c, b->air_temp_centi_c, TEMP_REDRAW_STEP_CENTI) ||
            moved(a->air_rh_centi_pct, b->air_rh_centi_pct, RH_REDRAW_STEP_CENTI));
}

static bool differs(const shown_state_t *a, const shown_state_t *b)
{
    if (a->battery_low || b->battery_low) {
        return a->battery_low != b->battery_low;
    }

    /* A reading appearing or disappearing is always worth a redraw: dashes and
     * a number are not a small difference. */
    if ((a->soil_percent < 0) != (b->soil_percent < 0) ||
        (a->battery_mv < 0) != (b->battery_mv < 0)) {
        return true;
    }

    const int soil_moved = a->soil_percent > b->soil_percent
                               ? a->soil_percent - b->soil_percent
                               : b->soil_percent - a->soil_percent;

    return soil_moved >= SOIL_DISPLAY_STEP_PERCENT || a->soil_level != b->soil_level ||
           moved(a->battery_mv, b->battery_mv, BATTERY_REDRAW_STEP_MV) ||
           a->battery_runtime != b->battery_runtime ||
           a->charging != b->charging ||
           a->battery_low != b->battery_low || climate_differs(a, b);
}

static esp_err_t panel_up(void)
{
    const eink_config_t config = {
        .spi_host = EPD_SPI_HOST,
        .pin_clk = PIN_EPD_CLK,
        .pin_mosi = PIN_EPD_MOSI,
        .pin_cs = PIN_EPD_CS,
        .pin_dc = PIN_EPD_DC,
        .pin_rst = PIN_EPD_RST,
        .pin_busy = PIN_EPD_BUSY,
        .pin_power = PIN_EPD_POWER,
        .power_active_low = EPD_POWER_ACTIVE_LOW,
    };
    return eink_init(&config);
}

/* Unconditional on every path: the rail comes down whether the refresh worked
 * or not, and the controller goes to sleep. The image stays on the glass by
 * itself. */
static void panel_down(void)
{
    const esp_err_t err = eink_power_off();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel did not power down: %s", esp_err_to_name(err));
    }
}

esp_err_t app_display_show_setup(const char *qr_text, const char *ip)
{
    esp_err_t err = panel_up();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "panel init failed: %s - no setup screen", esp_err_to_name(err));
        return err;
    }

    const int64_t started_us = esp_timer_get_time();
    err = app_screen_draw_setup(qr_text, ip);
    if (err == ESP_OK) {
        /* Full waveform: a QR code with ghosting of the moisture screen behind
         * it is the one picture on this device that has to be read by a
         * machine. */
        err = eink_refresh(true);
    }
    const int64_t elapsed_ms = (esp_timer_get_time() - started_us) / 1000;

    /* The glass no longer shows a reading, so whatever the next normal cycle
     * measures has to be drawn - even if it matches the last one. */
    s_have_frame = false;

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "setup QR code shown in %lld ms", elapsed_ms);
    } else {
        ESP_LOGW(TAG, "setup screen failed after %lld ms: %s", elapsed_ms, esp_err_to_name(err));
    }
    panel_down();
    return err;
}

esp_err_t app_display_show_settings(void)
{
    esp_err_t err = panel_up();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "panel init failed: %s - no settings screen", esp_err_to_name(err));
        return err;
    }

    const int64_t started_us = esp_timer_get_time();
    app_screen_draw_settings();
    /* Full waveform: small text over the ghost of the big moisture number is
     * hard to read, and this screen is only ever looked at closely. */
    err = eink_refresh(true);
    const int64_t elapsed_ms = (esp_timer_get_time() - started_us) / 1000;

    /* Same as after setup: the next normal cycle must redraw the reading. */
    s_have_frame = false;

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "settings screen shown in %lld ms", elapsed_ms);
    } else {
        ESP_LOGW(TAG, "settings screen failed after %lld ms: %s", elapsed_ms,
                 esp_err_to_name(err));
    }
    panel_down();
    return err;
}

void app_display_update(const app_sample_t *sample, bool battery_low)
{
    if (sample == NULL) {
        return;
    }

    const shown_state_t state = state_of(sample, battery_low);
    if (s_have_frame && !differs(&state, &s_shown)) {
        return;
    }

    esp_err_t err = panel_up();
    if (err != ESP_OK) {
        /* Not fatal and not retried here: the measurement is already in the log
         * and on its way to MQTT, and the next cycle will try again. The
         * component brings its own rail back down on this path. */
        ESP_LOGW(TAG, "panel init failed: %s - screen not updated", esp_err_to_name(err));
        return;
    }

    const int64_t started_us = esp_timer_get_time();

    app_screen_draw(sample, battery_low);

    /* The first frame of a boot gets the full waveform: nothing is known about
     * what is on the glass, and a partial refresh on top of an unknown image
     * keeps whatever ghost was there. After that the component decides,
     * promoting to a full refresh on its own schedule. */
    err = eink_refresh(battery_low || !s_have_frame);
    const int64_t elapsed_ms = (esp_timer_get_time() - started_us) / 1000;

    if (err == ESP_OK) {
        s_shown = state;
        s_have_frame = true;
        /* The duration is logged because it is the one cost of this feature
         * that is easy to forget: a colour-panel refresh keeps the measure
         * task blocked for many seconds. */
        ESP_LOGI(TAG, "screen updated in %lld ms: soil %d %%, vbat %d mV%s%s", elapsed_ms,
                 sample->soil_percent, sample->battery_mv, sample->charging ? ", charging" : "",
                 battery_low ? ", battery low" : "");
    } else {
        ESP_LOGW(TAG, "refresh failed after %lld ms: %s", elapsed_ms, esp_err_to_name(err));
    }

    panel_down();
}
