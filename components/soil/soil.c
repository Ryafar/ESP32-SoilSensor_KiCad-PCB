#include "soil.h"

#include <inttypes.h>

#include "driver/ledc.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "soil";

/* Nominal full scale of ADC_ATTEN_DB_12, used only when the chip carries no
 * calibration data in efuse. */
#define UNCALIBRATED_FULL_SCALE_MV 3100
#define ADC_MAX_RAW 4095

#define PWM_MODE   LEDC_LOW_SPEED_MODE   // the only mode the C6 has
/* PLL_F80M: at 500 kHz that leaves 7 bits of duty, and 50 % needs one. The
 * slower default clock source could not reach the frequencies the bring-up
 * sweep showed to be useful. */
#define PWM_CLK    LEDC_USE_PLL_DIV_CLK
#define PWM_CLK_HZ 80000000

static soil_config_t s_config;
static adc_channel_t s_channel;
static adc_cali_handle_t s_cali;
static bool s_initialised;

static uint32_t s_duty_half;

/* ledc_update_duty() also re-enables the output ledc_stop() switched off, so
 * starting is just re-applying the 50 % duty. */
static esp_err_t drive_start(void)
{
    ESP_RETURN_ON_ERROR(ledc_set_duty(PWM_MODE, s_config.ledc_channel, s_duty_half), TAG,
                        "set duty failed");
    return ledc_update_duty(PWM_MODE, s_config.ledc_channel);
}

/* Parks the pin low through LEDC's idle level rather than handing it back to
 * GPIO, so the channel keeps the pin for the life of the driver and is never
 * re-configured - ledc_channel_config() a second time warns about its own
 * earlier claim on the pin. */
static void drive_stop(void)
{
    ledc_stop(PWM_MODE, s_config.ledc_channel, 0);
}

/* pdMS_TO_TICKS truncates: a settle below one tick (10 ms at
 * CONFIG_FREERTOS_HZ=100) would not delay at all, and the reading would be the
 * detector's level from before the drive started. */
static void settle(void)
{
    const TickType_t ticks = pdMS_TO_TICKS(s_config.settle_ms);
    vTaskDelay(ticks == 0 ? 1 : ticks);
}

static esp_err_t read_averaged_mv(int *out_mv)
{
    int raw = 0;

    /* First conversion after the channel has been idle is the least
     * trustworthy; discarded rather than averaged in. */
    ESP_RETURN_ON_ERROR(adc_oneshot_read(s_config.adc, s_channel, &raw), TAG,
                        "discard conversion failed");

    int sum = 0;
    for (int i = 0; i < s_config.samples; i++) {
        ESP_RETURN_ON_ERROR(adc_oneshot_read(s_config.adc, s_channel, &raw), TAG,
                            "conversion %d failed", i);
        sum += raw;
    }
    const int average_raw = sum / s_config.samples;

    if (s_cali != NULL && adc_cali_raw_to_voltage(s_cali, average_raw, out_mv) == ESP_OK) {
        return ESP_OK;
    }
    *out_mv = average_raw * UNCALIBRATED_FULL_SCALE_MV / ADC_MAX_RAW;
    return ESP_OK;
}

/* Wet reads low and dry reads high, so the percentage runs against the voltage.
 * Clamped, because the readings step outside the two calibration points (air
 * is drier than any soil), and 103 % is a number nobody wants to explain. */
static int to_percent(int mv)
{
    const int span = s_config.dry_mv - s_config.wet_mv;
    if (span <= 0) {
        return -1; // calibration is nonsense; say so rather than divide by it
    }
    const int percent = (s_config.dry_mv - mv) * 100 / span;
    if (percent < 0) {
        return 0;
    }
    if (percent > 100) {
        return 100;
    }
    return percent;
}

static esp_err_t configure_pwm(void)
{
    const uint32_t bits = ledc_find_suitable_duty_resolution(PWM_CLK_HZ, s_config.pwm_freq_hz);
    ESP_RETURN_ON_FALSE(bits > 0, ESP_ERR_INVALID_ARG, TAG, "%" PRIu32 " Hz is out of reach",
                        s_config.pwm_freq_hz);
    s_duty_half = 1u << (bits - 1);

    const ledc_timer_config_t timer = {
        .speed_mode = PWM_MODE,
        .duty_resolution = bits,
        .timer_num = s_config.ledc_timer,
        .freq_hz = s_config.pwm_freq_hz,
        .clk_cfg = PWM_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "timer config failed");

    const ledc_channel_config_t channel = {
        .gpio_num = s_config.pwm_gpio,
        .speed_mode = PWM_MODE,
        .channel = s_config.ledc_channel,
        .timer_sel = s_config.ledc_timer,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), TAG, "channel config failed");
    drive_stop();
    return ESP_OK;
}

static esp_err_t configure_adc(void)
{
    adc_unit_t unit;
    ESP_RETURN_ON_ERROR(adc_oneshot_io_to_channel(s_config.meas_gpio, &unit, &s_channel),
                        TAG, "GPIO%d is not an ADC pin", s_config.meas_gpio);

    const adc_oneshot_chan_cfg_t chan_config = {
        /* The detector reaches ~3.2 V with the drive held high, so the widest
         * attenuation is the only one that fits. */
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_config.adc, s_channel, &chan_config),
                        TAG, "channel config failed");

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    const adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = unit,
        .chan = s_channel,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_config, &s_cali) != ESP_OK) {
        ESP_LOGW(TAG, "no calibration data in efuse, readings will be rough");
        s_cali = NULL;
    }
#endif
    return ESP_OK;
}

esp_err_t soil_init(const soil_config_t *config)
{
    ESP_RETURN_ON_FALSE(config != NULL, ESP_ERR_INVALID_ARG, TAG, "no config");
    ESP_RETURN_ON_FALSE(config->adc != NULL, ESP_ERR_INVALID_ARG, TAG, "no adc handle");
    ESP_RETURN_ON_FALSE(config->samples > 0, ESP_ERR_INVALID_ARG, TAG, "samples must be > 0");

    s_config = *config;
    if (s_config.dry_mv <= s_config.wet_mv) {
        /* Not fatal: the millivolts are still worth logging, and a missing
         * percentage is better spotted as a -1 than as a plausible number. */
        ESP_LOGW(TAG, "dry (%d mV) is not above wet (%d mV) - percent will read -1",
                 s_config.dry_mv, s_config.wet_mv);
    }

    ESP_RETURN_ON_ERROR(configure_pwm(), TAG, "pwm setup failed");
    ESP_RETURN_ON_ERROR(configure_adc(), TAG, "adc setup failed");
    s_initialised = true;
    return ESP_OK;
}

esp_err_t soil_deinit(void)
{
    if (!s_initialised) {
        return ESP_OK;
    }
    drive_stop();
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    if (s_cali != NULL) {
        adc_cali_delete_scheme_curve_fitting(s_cali);
        s_cali = NULL;
    }
#endif
    s_initialised = false;
    return ESP_OK;
}

esp_err_t soil_read(soil_reading_t *out)
{
    ESP_RETURN_ON_FALSE(s_initialised, ESP_ERR_INVALID_STATE, TAG, "not initialised");
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "no output");

    esp_err_t err = drive_start();
    int mv = 0;
    if (err == ESP_OK) {
        settle();
        err = read_averaged_mv(&mv);
    }
    /* Before the error check - the drive stops even when the conversion
     * failed. */
    drive_stop();
    ESP_RETURN_ON_ERROR(err, TAG, "reading the electrode failed");

    out->millivolts = mv;
    out->percent = to_percent(mv);
    return ESP_OK;
}
