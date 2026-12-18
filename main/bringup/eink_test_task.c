#include "eink_test_task.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "config.h"
#include "eink.h"
#include "eink_canvas.h"
#include "eink_panel.h"

static const char *TAG = "eink_test";

/* Partial-refresh step: a counter drawn this many times over one white page. */
#define PARTIAL_STEPS 5
#define PARTIAL_DIGIT_H (EINK_CANVAS_HEIGHT / 2)
#define PARTIAL_DIGIT_W (PARTIAL_DIGIT_H / 2)
#define PARTIAL_STROKE (PARTIAL_DIGIT_H / 8)

/* Long enough to look at the panel and compare it against the log line. */
#if EINK_PANEL_JD79660_COLOR
#define SCREEN_HOLD_MS 8000
#elif EINK_PANEL_SSD1680_BWR
#define SCREEN_HOLD_MS 8000
#else
#define SCREEN_HOLD_MS 4000
#endif

/* Patterns, and nothing else. If one of these is wrong the problem is the bus,
 * the controller or the panel - which is the whole question this task exists to
 * answer. Each line says what should be on the glass, so the log can be read
 * next to the panel.
 *
 * It used to draw the product's screen with made-up readings too. That moved
 * out with the layout itself: the layout now lives in main/app/app_screen.c,
 * and the two halves of the firmware do not include each other. Checking how
 * the layout looks is a job for the application build, which draws real
 * readings anyway. */
static const struct {
    const char *description;
    eink_pattern_t pattern;
} k_patterns[] = {
    {"all white - the glass should clear completely, no ghosting left over",
     EINK_PATTERN_WHITE},
    {"all black - fully dark. Grey or patchy means the waveform or the supply, "
     "not the drawing code",
     EINK_PATTERN_BLACK},
    {"black square in ONE quarter, thin frame around the whole screen. Which "
     "corner the square sits in tells you the orientation; a missing frame edge "
     "means the window is offset",
     EINK_PATTERN_QUADRANT},
#if EINK_PANEL_SSD1680_BWR
    {"8 px checkerboard, flush with all four edges. Diagonal "
#else
    {"25 px checkerboard, flush with all four edges. Diagonal "
#endif
     "stripes instead of squares means the row stride is wrong",
     EINK_PATTERN_CHECKER},
#if EINK_PANEL_JD79660_COLOR
    {"four horizontal bands, top to bottom: white, black, yellow, red. This is "
     "the only step that exercises the colour planes at all",
     EINK_PATTERN_COLORS},
#elif EINK_PANEL_SSD1680_BWR
    {"three horizontal bands, top to bottom: white, black, red. This exercises "
     "both image planes",
     EINK_PATTERN_COLORS},
#endif
};

void eink_test_task(void *arg)
{
    (void)arg;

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

    esp_err_t err = eink_init(&config);
    if (err != ESP_OK) {
        /* A timeout here means BUSY never released, which looks the same
         * whether the panel is missing, BUSY is on another pin, or the rail
         * never came up. PAPER_POWER polarity is no longer a suspect - it is
         * confirmed active low in config.h. */
        ESP_LOGE(TAG, "eink_init failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "check: is the FPC seated, is the panel picked in "
                      "eink_panel.h the one actually fitted, and is BUSY really "
                      "on GPIO%d", PIN_EPD_BUSY);
        vTaskDelete(NULL);
        return;
    }

#if EINK_PANEL_JD79660_COLOR
    ESP_LOGI(TAG, "four-colour panel: every refresh is a full one (~21 s) - "
                  "the controller has no partial mode. Five patterns, so budget "
                  "about two and a half minutes");
#elif EINK_PANEL_SSD1680_BWR
    ESP_LOGI(TAG, "three-colour panel: ~15 s full refresh with red, black/white-only "
                  "partial refresh afterwards");
#else
    ESP_LOGI(TAG, "black/white panel: ~2.5 s full refresh, ~0.5 s partial");
#endif

    for (size_t i = 0; i < sizeof(k_patterns) / sizeof(k_patterns[0]); i++) {
        ESP_LOGI(TAG, "pattern %u/%u: %s", (unsigned)(i + 1),
                 (unsigned)(sizeof(k_patterns) / sizeof(k_patterns[0])),
                 k_patterns[i].description);

        err = eink_show_pattern(k_patterns[i].pattern);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "pattern failed: %s - stopping here", esp_err_to_name(err));
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(SCREEN_HOLD_MS));
    }

#if !EINK_PANEL_JD79660_COLOR
    /* Partial refresh, after the patterns so a failure here cannot hide one of
     * them. The first frame is full because the last pattern may have left
     * red on the glass; the counter after it should change without a flash,
     * and in well under the full-refresh time. Inverted digits mean the
     * partial waveform drives the wrong polarity; grey digits or old digits
     * showing through mean it drives too briefly. */
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "partial refresh: white page (full), then counting 1..%d in black "
                      "with no flash between digits", PARTIAL_STEPS);
        eink_canvas_clear(EINK_WHITE);
        err = eink_refresh(true);
        for (int i = 1; err == ESP_OK && i <= PARTIAL_STEPS; i++) {
            eink_canvas_clear(EINK_WHITE);
            eink_canvas_digit((EINK_CANVAS_WIDTH - PARTIAL_DIGIT_W) / 2,
                              (EINK_CANVAS_HEIGHT - PARTIAL_DIGIT_H) / 2, PARTIAL_DIGIT_W,
                              PARTIAL_DIGIT_H, PARTIAL_STROKE, i, EINK_BLACK);
            const int64_t started_us = esp_timer_get_time();
            err = eink_refresh(false);
            ESP_LOGI(TAG, "digit %d: %s in %lld ms", i, esp_err_to_name(err),
                     (esp_timer_get_time() - started_us) / 1000);
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "partial refresh step failed: %s", esp_err_to_name(err));
        }
    }
#endif

    /* The last image stays on the glass with the rail down - that is the whole
     * point of e-paper, and it is also the state the device sleeps in. */
    err = eink_power_off();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "eink_power_off failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "panel asleep and rail down, image should still be readable");
    }

    vTaskDelete(NULL);
}
