#include "soil_test_task.h"

#include <stdbool.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "soil_test";

#define PWM_MODE    LEDC_LOW_SPEED_MODE // the only mode the C6 has
#define PWM_TIMER   LEDC_TIMER_0
#define PWM_CHANNEL LEDC_CHANNEL_0
#define PWM_CLK     LEDC_USE_PLL_DIV_CLK
#define PWM_CLK_HZ  80000000 // PLL_F80M; caps the sweep at 8 MHz with 3-bit duty

/* The detector discharges through 1 MOhm into 1 nF, tau = 1 ms, so after
 * 30 ms any previous step is long gone. Also comfortably above one FreeRTOS
 * tick, which pdMS_TO_TICKS would otherwise truncate to nothing. */
#define SETTLE_MS     30
#define ADC_SAMPLES   32
#define ROUND_PAUSE_MS 2000
#define BUTTON_POLL_MS 20

/* The first sweep (100 kHz-8 MHz) put the corner in air near 1 MHz, about
 * 15 pF in total, and the largest air-to-hand change at 500 kHz (-500 mV);
 * 4 and 8 MHz moved by less than 80 mV and are dropped. Finer steps where the
 * change is, plus 100/150 kHz in case wet soil saturates the middle. */
static const uint32_t k_sweep_hz[] = {
    100000, 150000, 200000, 300000, 400000, 500000, 700000, 1000000, 2000000,
};
#define SWEEP_LEN (sizeof(k_sweep_hz) / sizeof(k_sweep_hz[0]))

static adc_channel_t s_channel;
static adc_cali_handle_t s_cali;

static void setup_adc(const soil_test_config_t *cfg)
{
    adc_unit_t unit;
    ESP_ERROR_CHECK(adc_oneshot_io_to_channel(cfg->meas_gpio, &unit, &s_channel));
    ESP_LOGI(TAG, "SOIL_MEAS on GPIO%d is ADC%d channel %d", cfg->meas_gpio,
             unit + 1, s_channel);

    /* Full range: the DC ceiling is ~3 V. */
    const adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(cfg->adc, s_channel, &chan_cfg));

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = unit,
        .chan = s_channel,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) != ESP_OK) {
        ESP_LOGW(TAG, "no calibration data in efuse, readings are raw counts");
        s_cali = NULL;
    }
#endif
}

/* Average of ADC_SAMPLES readings in mV (raw counts without calibration).
 * The spread is logged as well: the 1 nF is only a peak detector, so some
 * ripple at the drive frequency is expected, and a large spread says the
 * average is hiding it. */
static int read_mv(adc_oneshot_unit_handle_t adc, int *spread)
{
    int sum = 0, lo = 1 << 30, hi = -1;
    for (int i = 0; i < ADC_SAMPLES; i++) {
        int raw = 0, mv = 0;
        if (adc_oneshot_read(adc, s_channel, &raw) != ESP_OK) {
            return -1;
        }
        if (s_cali == NULL || adc_cali_raw_to_voltage(s_cali, raw, &mv) != ESP_OK) {
            mv = raw;
        }
        sum += mv;
        lo = mv < lo ? mv : lo;
        hi = mv > hi ? mv : hi;
    }
    *spread = hi - lo;
    return sum / ADC_SAMPLES;
}

/* Retimes the PWM to freq_hz at 50 % duty and starts it. The channel itself is
 * configured once in attach_pwm(): calling ledc_channel_config() again would
 * re-reserve a pin LEDC already holds, and the driver warns "GPIO is not
 * usable" about its own earlier claim. */
static esp_err_t start_pwm(uint32_t freq_hz)
{
    /* The highest resolution the divider allows: at 8 MHz that is 3 bits, but
     * 50 % duty only needs one. */
    const uint32_t bits = ledc_find_suitable_duty_resolution(PWM_CLK_HZ, freq_hz);
    if (bits == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const ledc_timer_config_t timer = {
        .speed_mode = PWM_MODE,
        .duty_resolution = bits,
        .timer_num = PWM_TIMER,
        .freq_hz = freq_hz,
        .clk_cfg = PWM_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        return err;
    }
    /* The duty is counted in the new resolution, so it is set again with
     * every frequency. ledc_update_duty() also re-enables the output that
     * hold_level() switched off. */
    err = ledc_set_duty(PWM_MODE, PWM_CHANNEL, 1u << (bits - 1));
    if (err != ESP_OK) {
        return err;
    }
    return ledc_update_duty(PWM_MODE, PWM_CHANNEL);
}

/* Claims the pin for the LEDC channel - once, for the life of the task. */
static esp_err_t attach_pwm(const soil_test_config_t *cfg)
{
    ESP_RETURN_ON_ERROR(start_pwm(k_sweep_hz[0]), TAG, "first timer config");
    const ledc_channel_config_t channel = {
        .gpio_num = cfg->pwm_gpio,
        .speed_mode = PWM_MODE,
        .channel = PWM_CHANNEL,
        .timer_sel = PWM_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    return ledc_channel_config(&channel);
}

/* Holds the pin at a static level through the LEDC idle output, so the pin
 * never changes owner between the static and the PWM steps. */
static void hold_level(uint32_t level)
{
    ledc_stop(PWM_MODE, PWM_CHANNEL, level);
}

static int measure_static(const soil_test_config_t *cfg, uint32_t level, int *spread)
{
    hold_level(level);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    return read_mv(cfg->adc, spread);
}

/* The situations to compare, in order. Each log line carries the current
 * label, so the log can be read later without remembering when the spike
 * moved. */
static const struct {
    const char *label;
    const char *instruction;
} k_steps[] = {
    {"air", "hold the board by its edges, spike free in the air"},
    {"hand", "wrap your hand around the spike"},
    /* Soil steps, for when soil is at hand:
     * {"dry soil", "push the spike into DRY soil, up to the shoulder"},
     * {"wet soil", "water the soil (or use a glass of water) - spike only, "
     *              "keep the electronics dry"}, */
};
#define STEP_COUNT (sizeof(k_steps) / sizeof(k_steps[0]))

static void announce_step(size_t step)
{
    ESP_LOGW(TAG, "==== STEP %u/%u: %s ====", (unsigned)(step + 1),
             (unsigned)STEP_COUNT, k_steps[step].label);
    ESP_LOGW(TAG, "     %s.", k_steps[step].instruction);
    ESP_LOGW(TAG, "     Wait for at least 3 lines, then press K2 for the next step.");
}

/* Sleeps for the round pause while watching K2. The board's 10k/100 nF
 * debounces the button, so a 20 ms poll sees each press exactly once.
 * Returns true if K2 was pressed. */
static bool pause_and_watch_button(int button_gpio, bool *was_pressed)
{
    bool pressed_now = false;
    for (int t = 0; t < ROUND_PAUSE_MS; t += BUTTON_POLL_MS) {
        const bool down = gpio_get_level(button_gpio) == 0;
        if (down && !*was_pressed) {
            pressed_now = true;
        }
        *was_pressed = down;
        if (pressed_now) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
    }
    return pressed_now;
}

void soil_test_task(void *arg)
{
    const soil_test_config_t *cfg = arg;

    setup_adc(cfg);
    /* Bring the channel up once so hold_level() has something to stop, and
     * park it low straight away. */
    ESP_ERROR_CHECK(attach_pwm(cfg));
    hold_level(0);

    /* Pulled up on the board; the internal pull stays off. */
    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << cfg->button_gpio,
        .mode = GPIO_MODE_INPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&button));

    char header[200];
    int n = snprintf(header, sizeof(header), "columns: step | off | DC |");
    for (size_t i = 0; i < SWEEP_LEN && n < (int)sizeof(header); i++) {
        n += snprintf(header + n, sizeof(header) - n, " %lukHz",
                      (unsigned long)(k_sweep_hz[i] / 1000));
    }
    ESP_LOGI(TAG, "%s  (all mV, +-spread)", header);

    size_t step = 0;
    bool was_pressed = false;
    announce_step(step);

    while (1) {
        char line[256];
        int spread = 0;

        const int off_mv = measure_static(cfg, 0, &spread);
        n = snprintf(line, sizeof(line), "[%s] off %d | ", k_steps[step].label, off_mv);
        const int dc_mv = measure_static(cfg, 1, &spread);
        n += snprintf(line + n, sizeof(line) - n, "DC %d |", dc_mv);

        for (size_t i = 0; i < SWEEP_LEN; i++) {
            const esp_err_t err = start_pwm(k_sweep_hz[i]);
            if (err != ESP_OK) {
                n += snprintf(line + n, sizeof(line) - n, " err");
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
            const int mv = read_mv(cfg->adc, &spread);
            n += snprintf(line + n, sizeof(line) - n, " %d+-%d", mv, spread / 2);
        }

        /* Idle low between rounds, the same state the firmware will sleep in:
         * the detector discharges and no current flows into the electrode. */
        hold_level(0);
        ESP_LOGI(TAG, "%s", line);

        if (off_mv > 100) {
            ESP_LOGW(TAG, "'off' should be ~0 mV - something besides the PWM "
                          "charges the detector, or SOIL_MEAS is not GPIO%d",
                     cfg->meas_gpio);
        }

        if (pause_and_watch_button(cfg->button_gpio, &was_pressed)) {
            step = (step + 1) % STEP_COUNT;
            if (step == 0) {
                ESP_LOGW(TAG, "==== all steps done - starting over ====");
            }
            announce_step(step);
        }
    }
}
