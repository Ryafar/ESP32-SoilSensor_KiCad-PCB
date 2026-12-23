/* The application: measure, log, report.
 *
 * The Â§2 sequence of docs/product-design.md: rails safe, charger configured,
 * battery read, threshold branch, soil sampled, published, drawn, asleep.
 *
 * There is no long-running program. With the deep sleep setting on the whole thing is
 * app_main -> measure once -> deep sleep, and the next wake is a fresh boot with
 * RAM cleared. What has to survive a cycle lives in RTC memory and is marked
 * RTC_DATA_ATTR: the measurement counter here, the last drawn screen in
 * app_display.c, the discovery flag in app_net.c. Everything else is rebuilt
 * from scratch every five minutes, which is a feature - there is no state to
 * get subtly wrong over a week of uptime.
 *
 * With deep sleep switched off in setup the same sequence is kept in a task on a vTaskDelay
 * instead. The measurement path is identical; only what happens at the end
 * differs. That is the bench mode, and it exists because a USB serial console
 * does not survive deep sleep (see the comment on the switch).
 *
 * What is not implemented yet, and is not pretended to be: SNTP and timestamps
 * (Â§5), reading the calibration and the settings from NVS (setup mode).
 */
#include "app_run.h"

#include <inttypes.h>
#include <limits.h>
#include <sys/param.h>
#include <time.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rtc_time.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "app_buffer.h"
#include "app_battery.h"
#include "app_display.h"
#include "app_net.h"
#include "app_power_time.h"
#include "aht20.h"
#include "app_sample.h"
#include "app_settings.h"
#include "app_setup.h"
#include "app_setup_button.h"
#include "battery.h"
#include "bq25186.h"
#include "charger_wakeup.h"
#include "config.h"
#include "rgb.h"
#include "soil.h"
#include "tmp112.h"

static const char *TAG = "app";

/* The panel init sequence, the canvas calls and the MQTT publish all run in
 * this one task. The framebuffer itself is on the heap. */
#define MEASURE_TASK_STACK 8192
#define MEASURE_TASK_PRIO 3

#define I2C_TIMEOUT_MS 100

/* ---------------------------------------------------------------------------
 * Behaviour switches. Everything that decides what this firmware does rather
 * than what the board is; the board itself is main/config.h. Eight lines, all
 * together, because hunting for them across a file is how one ends up shipping
 * a build with a test override still in it.
 *
 *   APP_ALLOW_SHIP_MODE  1  disconnect the cell for real at the threshold
 *   APP_ENABLE_NETWORK   1  bring the radio up and publish
 *   APP_ENABLE_DISPLAY   1  draw on the panel
 *   APP_K3_FEEDBACK_LED  1  flash the LED green when K3 woke the board
 *   APP_SOIL_TEST_MODE   0  stay awake, log the soil probe every 5 s, publish every minute
 *   APP_DEBUG_WAIT_FOR_MONITOR_MS  pause at boot so the serial monitor catches up
 *   APP_FAKE_BATTERY_MV  0  pretend the cell is at this voltage
 *   APP_FAKE_USB_ABSENT  0  pretend VIN is gone
 *
 * The last two are the only ones that must be 0 in anything but a test.
 * --------------------------------------------------------------------------- */

/* Ship mode on a flat cell (product design Â§3.2): at BATTERY_SHIP_MODE_MV with
 * no USB, the firmware tells the charger over I2C to open the BATFET, and the
 * cell is disconnected from the system before it can be discharged any
 * further. That is the whole reason the firmware watches the voltage at all -
 * the chip's own BUVLO at 3.0 V is a backstop, and 3.0 V under load is already
 * deep discharge for a LiPo.
 *
 * Armed. 0 keeps the branch running and logging without the final write, which
 * is what bench work wants when a threshold or the divider ratio is still being
 * checked.
 *
 * It cannot lock the board out: ship mode is refused while VIN is present, so a
 * board on USB always stays awake and flashable. */
#define APP_ALLOW_SHIP_MODE 1

/* 0 keeps the radio down: measure and log, publish nothing. For looking at
 * readings on a bench with no broker reachable, where the reconnect attempt
 * otherwise prints an error every few seconds and buries the numbers.
 *
 * This is a switch about the device's own behaviour - not a per-sensor switch.
 * Which measurements happen is decided by the sequence in Â§2, from the cell
 * voltage and USB; isolating a single sensor is what main/bringup/ is for. */
#define APP_ENABLE_NETWORK 1

/* 0 leaves the e-paper panel alone. A refresh blocks the measure task for
 * 2.5 s on the black/white panel and around 21 s on the 1.54" four-colour one.
 * The 2.9" black/white/red panel also does a full refresh, which is a long
 * time to wait when the thing being debugged is a sensor reading.
 *
 * Which panel is fitted is a separate, build-time choice and lives in
 * components/eink/include/eink_panel.h. */
#define APP_ENABLE_DISPLAY 1

/* Deep sleep is a setting (app_settings()->deep_sleep, on the setup page):
 * on = measure once, then deep sleep for the measurement interval; off = the
 * same sequence in a task with a vTaskDelay, which is what a bench session
 * wants.
 *
 * The reason to keep the loop at all: deep sleep powers down the USB-Serial-JTAG
 * peripheral, so the board disappears from USB on every cycle and the serial
 * monitor has to reconnect - with a 60 s interval that makes the log nearly
 * unreadable. When sleeping, watch MQTT rather than the console. */

/* 1 = the LED lights green for APP_K3_FEEDBACK_MS right after a K3 press was
 * recognised, before anything else happens. A debugging aid: the serial
 * monitor reconnects only after the boot lines are gone, and green appears on
 * no other wake, so it is the one way to see at a glance that the press got
 * through. Costs that much LED current and wake time per press - 0 for a
 * board that is left alone. */
#define APP_K3_FEEDBACK_LED 1
#define APP_K3_FEEDBACK_MS  1000

/* 1 = soil calibration on the bench: no sleep, whatever APP_USE_DEEP_SLEEP
 * says, so the USB console stays connected. The probe is read and logged
 * every SOIL_TEST_LOG_MS - fast enough to watch the voltage settle while it
 * goes into water or soil - and every SOIL_TEST_PUBLISH_MS a full measurement
 * is published as usual, followed by the minute's min/max/mean, which is the
 * number to take into setup as the dry or wet point.
 *
 * The screen is not redrawn: a refresh blocks the loop for 12-21 s, a gap
 * in exactly the readings this mode exists for. Network settings come from
 * NVS, or secrets.h where NVS has none, as always. */
#define APP_SOIL_TEST_MODE   0
#define SOIL_TEST_LOG_MS     5000
#define SOIL_TEST_PUBLISH_MS 60000

/* Milliseconds to wait at the very start of every boot, before the first log
 * line. Deep sleep drops the USB-Serial-JTAG connection, and the host needs
 * roughly 1-1.5 s to re-enumerate the port and the monitor to reopen it -
 * everything logged before that is lost, which is exactly the part that says
 * why the board woke. A debugging aid that costs this much awake time per
 * cycle; 0 for anything running on a cell. */
#define APP_DEBUG_WAIT_FOR_MONITOR_MS 2500

/* 1 = start setup mode on every boot that is not a deep-sleep wake, configured
 * or not. A bench shortcut: on a running device, K3 then K2 does the same
 * without a reflash (product design Â§8.1).
 * After the session - saved or timed out - the device restarts once into its
 * normal cycle, so flashing with this at 1 does not trap it in setup. 0 for a
 * board that is meant to be left alone: an unconfigured board starts setup by
 * itself either way. */
#define APP_DEBUG_FORCE_SETUP 0

/* Bench overrides for the battery branches, which are otherwise untestable
 * without draining a cell for days or hanging a supply off the connector.
 *
 * APP_FAKE_BATTERY_MV replaces the measured cell voltage; 0 uses the real one.
 * APP_FAKE_USB_ABSENT makes the decision believe VIN is gone. Both are needed
 * together to reach LOW BATTERY on a bench: with USB actually present the
 * sequence goes to CHARGE WAIT, which is correct and exactly what it should do.
 *
 * They fake the *decision inputs*, not the hardware. Charging keeps following
 * the charger's real VIN bit, so a board on USB still charges while pretending
 * not to be - the log line shows usb=0 next to charging enabled, which looks
 * odd and is honest.
 *
 * Both are logged loudly on every cycle, because a forgotten override publishes
 * a wrong battery voltage to Home Assistant for as long as it stays set. Never
 * combine them with APP_ALLOW_SHIP_MODE unless that is precisely the test. */
#define APP_FAKE_BATTERY_MV 0
#define APP_FAKE_USB_ABSENT 0

/* What the sequence decided this cycle. Logged by name, because "which branch
 * did it take" is the first question about any reading. */
typedef enum {
    CYCLE_MEASURE = 0,  // cell is fine, take a reading
    CYCLE_MEASURE_NO_CELL, // cell unreadable but USB is feeding the board: measure anyway
    CYCLE_CHARGE_WAIT,  // low but on USB: charging, measure anyway
    CYCLE_LOW_BATTERY,  // low and no USB: ship mode
    CYCLE_NO_BATTERY,   // cell unreadable and no USB either: measure nothing
} cycle_decision_t;

static i2c_master_bus_handle_t s_i2c_bus;
static adc_oneshot_unit_handle_t s_adc;

/* Survives deep sleep: it is the sequence number in the MQTT payload, and a
 * counter that restarted at 1 every cycle would make a gap in the data
 * indistinguishable from a reboot. */
static RTC_DATA_ATTR uint32_t s_measurements;
static RTC_DATA_ATTR uint32_t s_measurement_cycles;
static RTC_DATA_ATTR uint32_t s_deep_sleep_wakes;
static RTC_DATA_ATTR app_power_time_t s_power_time;
static RTC_DATA_ATTR app_battery_runtime_t s_battery_runtime;

/* When the next scheduled measurement is due, on the RTC clock (seconds since
 * the last cold boot). Kept so that a wake that is not a measurement - a
 * charger event on /INT - can go back to sleep for the rest of the interval
 * instead of restarting it, which would let a chatty charger push the
 * measurement out indefinitely. 0 = nothing scheduled yet. */
static RTC_DATA_ATTR uint32_t s_next_measurement_s;

/* Set when K3 woke the board: this cycle publishes and redraws whatever the
 * PUBLISH_EVERY_N_MEASUREMENTS divisor says. Pressing a button and seeing
 * nothing happen for half an hour is not a feature. */
static bool s_force_report;

/* What woke this boot, for the "sleeping" line at the end of the cycle - the
 * one line the serial monitor reliably catches, since it reconnects only after
 * the boot messages have gone by. The counters survive sleep, so one line
 * also says whether /INT has ever woken the chip at all. */
static const char *s_wake_reason = "cold boot";
static RTC_DATA_ATTR uint32_t s_int_wakes;
static RTC_DATA_ATTR uint32_t s_k3_presses;

/* Whether the optional sensors came up this wake. Only ever true for a sensor
 * that is switched on; a sensor that is on but did not answer at init stays
 * false and is not asked again until the next wake. */
static bool s_air_ready;
static bool s_soil_temp_ready;

/* The optional readings of this wake, taken by read_climate() before the
 * radio and the panel warm the board, and copied into the sample later. */
static struct {
    bool has_soil_temp;
    int32_t soil_temp_centi_c;
    bool has_air;
    aht20_reading_t air;
} s_climate;

static const char *decision_name(cycle_decision_t decision)
{
    switch (decision) {
    case CYCLE_MEASURE:
        return "MEASURE";
    case CYCLE_MEASURE_NO_CELL:
        return "MEASURE (no cell, on USB)";
    case CYCLE_CHARGE_WAIT:
        return "CHARGE WAIT";
    case CYCLE_LOW_BATTERY:
        return "LOW BATTERY";
    case CYCLE_NO_BATTERY:
        return "NO BATTERY READING";
    }
    return "?";
}

/* NVS is shared - the settings live there, and so does the WiFi driver's RF
 * calibration - so it is opened here, by the entry point, like the I2C bus and
 * the ADC unit. */
static esp_err_t init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* Unusable after a partition change or an IDF upgrade. Erasing it
         * loses the saved settings too - the device then comes up as if it
         * had never been set up, which is the honest state. */
        ESP_LOGW(TAG, "NVS unusable (%s), erasing it - settings and RF calibration "
                      "are lost", esp_err_to_name(err));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs erase failed");
        err = nvs_flash_init();
    }
    return err;
}

static esp_err_t init_i2c(void)
{
    const i2c_master_bus_config_t bus_config = {
        .i2c_port = -1, // let the driver pick a free port
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&bus_config, &s_i2c_bus);
}

/* ADC1 is shared: the battery divider is on GPIO0, the soil probe on GPIO1.
 * The unit can only be created once, so this file owns it and lends the
 * handle to both drivers. */
static esp_err_t init_adc(void)
{
    const adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = ADC_UNIT_1,
    };
    return adc_oneshot_new_unit(&init_config, &s_adc);
}

/* Every status colour goes through here, so the LED setting is applied in one
 * place. A status the setting hides turns the LED off rather than leaving the
 * previous colour on. Button feedback calls rgb_set() directly on purpose. */
static void show_status(rgb_status_t status)
{
    bool shown = false;
    switch (app_settings()->led_mode) {
    case APP_LED_ALL:
        shown = true;
        break;
    case APP_LED_WARNINGS:
        shown = status == RGB_STATUS_BATTERY_LOW || status == RGB_STATUS_FAULT;
        break;
    default:
        break;
    }
    rgb_set_status(shown ? status : RGB_STATUS_OFF);
}

static esp_err_t init_drivers(void)
{
    const rgb_config_t rgb_cfg = {
        .gpio_num = PIN_RGB_DIN,
        .brightness = (uint8_t)app_settings()->led_brightness,
        .power_gpio = PIN_RGB_POWER,
        .power_active_low = RGB_POWER_ACTIVE_LOW,
    };
    ESP_RETURN_ON_ERROR(rgb_init(&rgb_cfg), TAG, "rgb init failed");
    show_status(RGB_STATUS_BOOT);

    ESP_RETURN_ON_ERROR(init_i2c(), TAG, "i2c bus failed");

    const bq25186_config_t charger_cfg = {
        .bus = s_i2c_bus,
        .device_address = BQ25186_I2C_ADDR,
        .scl_speed_hz = I2C_CLK_HZ,
        .timeout_ms = I2C_TIMEOUT_MS,
        /* /CE is left alone. Since rev 0.2.0 the board's pull-down enables
         * charging whenever VIN is present, and /CE does nothing without VIN -
         * so there is nothing to decide. Driving it high would only cost
         * ~330 uA through the pull-down. */
        .ce_gpio = PIN_CHARGE_EN,
        .drive_ce_pin = false,
    };
    ESP_RETURN_ON_ERROR(bq25186_init(&charger_cfg), TAG, "charger init failed");
    ESP_RETURN_ON_ERROR(bq25186_probe(), TAG,
                        "the charger does not answer on the bus - nothing below "
                        "this can be trusted");

    /* The optional sensors are not ESP_RETURN_ON_ERROR: a board without the
     * spike, or a spike with a broken trace, still has to measure moisture and
     * reach deep sleep. A failure here is logged and reported as null. */
    if (app_settings()->air) {
        const aht20_config_t aht20_cfg = {
            .bus = s_i2c_bus,
            .device_address = AHT20_I2C_ADDR,
            .scl_speed_hz = I2C_CLK_HZ,
            .timeout_ms = I2C_TIMEOUT_MS,
        };
        const esp_err_t err = aht20_init(&aht20_cfg);
        s_air_ready = err == ESP_OK;
        if (!s_air_ready) {
            ESP_LOGW(TAG, "air sensor init failed: %s - reporting null",
                     esp_err_to_name(err));
        }
    }
    if (app_settings()->soil_temperature) {
        const tmp112_config_t tmp112_cfg = {
            .bus = s_i2c_bus,
            .device_address = TMP112_I2C_ADDR,
            .scl_speed_hz = I2C_CLK_HZ,
            .timeout_ms = I2C_TIMEOUT_MS,
        };
        /* Also puts the part into shutdown, which is the state it has to be in
         * for the rest of the wake and through the sleep after it. */
        const esp_err_t err = tmp112_init(&tmp112_cfg);
        s_soil_temp_ready = err == ESP_OK;
        if (!s_soil_temp_ready) {
            ESP_LOGW(TAG, "soil temperature sensor init failed: %s - reporting null",
                     esp_err_to_name(err));
        }
    }

    ESP_RETURN_ON_ERROR(init_adc(), TAG, "adc unit failed");

    const battery_config_t battery_cfg = {
        .adc = s_adc,
        .meas_gpio = PIN_BAT_MEAS,
        .enable_gpio = PIN_BAT_MEAS_EN,
        .int_gpio = PIN_CHARGER_INT,
        .power_good_gpio = PIN_POWER_GOOD,
        .enable_active_high = BAT_MEAS_EN_ACTIVE_HIGH,
        .divider_ratio = BATTERY_DIVIDER_RATIO,
        .settle_ms = BATTERY_SETTLE_MS,
        .samples = BATTERY_ADC_SAMPLES,
    };
    ESP_RETURN_ON_ERROR(battery_init(&battery_cfg), TAG, "battery init failed");

    const soil_config_t soil_cfg = {
        .adc = s_adc,
        .meas_gpio = PIN_SOIL_MEAS,
        .pwm_gpio = PIN_SOIL_PWM,
        .pwm_freq_hz = SOIL_PWM_FREQ_HZ,
        .ledc_timer = SOIL_LEDC_TIMER,
        .ledc_channel = SOIL_LEDC_CHANNEL,
        .settle_ms = SOIL_SETTLE_MS,
        .samples = SOIL_ADC_SAMPLES,
        .dry_mv = app_settings()->soil_dry_mv,
        .wet_mv = app_settings()->soil_wet_mv,
    };
    ESP_RETURN_ON_ERROR(soil_init(&soil_cfg), TAG, "soil init failed");

    return ESP_OK;
}

/* The charger's watchdog reverts every register to its defaults after 160 s
 * without an I2C transaction, so the charge current is rewritten every cycle
 * rather than once at boot (product design Â§3.3). Configuration here is
 * stateless by design, not by oversight. */
static void configure_charger(void)
{
    const esp_err_t err = bq25186_set_charge_current(app_settings_charge_current_ma());
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not set the charge current: %s", esp_err_to_name(err));
    }
}

/* The temperature sensors, read as early in the wake as the bus allows.
 *
 * Measured on rev 0.2.0 (bring-up Â§8): with the board running, the AHT20 reads
 * ~3.7 degC above the room, and its humidity is correct for that warmer air -
 * i.e. too low for the room. The heat is the ESP32, the radio and the charger,
 * not the sensor, so the only firmware lever is when to read: after deep
 * sleep, before WiFi and the panel have run. ~130 ms for both parts.
 *
 * Done for every wake that measures, whatever the battery decision turns out
 * to be: a few milliwatts for a tenth of a second is nothing even on a cell at
 * the threshold, and deciding first would mean reading after the radio. */
static void read_climate(void)
{
    s_climate.has_air = false;
    s_climate.has_soil_temp = false;

    if (s_air_ready) {
        const esp_err_t err = aht20_read(&s_climate.air);
        s_climate.has_air = err == ESP_OK;
        if (!s_climate.has_air) {
            ESP_LOGW(TAG, "air reading failed: %s", esp_err_to_name(err));
        }
    }
    if (s_soil_temp_ready) {
        const esp_err_t err = tmp112_read(&s_climate.soil_temp_centi_c);
        s_climate.has_soil_temp = err == ESP_OK;
        if (!s_climate.has_soil_temp) {
            ESP_LOGW(TAG, "soil temperature reading failed: %s", esp_err_to_name(err));
        }
    }
}

/* Wrapper so the switch appears once instead of at every call site. */
static void update_display(const app_sample_t *sample, bool battery_low)
{
#if APP_ENABLE_DISPLAY && !APP_SOIL_TEST_MODE
    app_display_update(sample, battery_low);
#else
    (void)sample;
    (void)battery_low;
#endif
}

/* Which cycles talk to the world. Measuring is cheap and happens every wake;
 * the radio and the panel are the expensive pair and they share this cadence.
 *
 * The first measurement after a cold boot always reports, whatever the divisor
 * says. Otherwise a freshly flashed or freshly reset board is silent for
 * PUBLISH_EVERY_N_MEASUREMENTS cycles - half an hour at the design interval -
 * and Home Assistant does not know it exists, because the discovery
 * configuration rides along with the first publish. One extra radio cycle per
 * cold boot is not a power problem; a device that looks dead for thirty minutes
 * after every reset is a usability one.
 *
 * The counter lives in RTC memory, so "sequence 1" means exactly "RTC memory
 * was just zeroed", which is the same thing as a cold boot. */
static bool is_reporting_cycle(uint32_t sequence)
{
    return sequence == 1 || sequence % app_settings()->publish_every == 0;
}

#if APP_ENABLE_NETWORK
static void stop_network(void)
{
    const esp_err_t err = app_net_stop();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "network shutdown failed: %s", esp_err_to_name(err));
    }
}

static void report_empty_battery(void)
{
    if (!app_settings_use_network()) {
        return;
    }
    const esp_err_t start_err = app_net_start();
    if (start_err == ESP_OK) {
        const esp_err_t err = app_net_publish_status(APP_DEVICE_STATUS_BATTERY_EMPTY);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "empty battery status not delivered: %s", esp_err_to_name(err));
        }
    } else {
        ESP_LOGW(TAG, "network unavailable for empty battery status: %s",
                 esp_err_to_name(start_err));
    }
    stop_network();
}
#endif

static cycle_decision_t decide(const battery_reading_t *battery, bool battery_valid,
                               bool usb_present)
{
    if (!battery_valid) {
        /* No cell fitted, or the divider did not switch in. On USB that is the
         * normal bench case - the board is fed from VIN, so the soil rail and
         * the radio are not drawing from a cell whose voltage is unknown, and
         * skipping the measurement would mean a board on a desk that never
         * measures anything.
         *
         * On battery alone it is the opposite: the one thing the thresholds
         * exist to prevent is loading a cell that might be flat. */
        return usb_present ? CYCLE_MEASURE_NO_CELL : CYCLE_NO_BATTERY;
    }
    if (battery->millivolts >= BATTERY_RECOVER_MV) {
        return CYCLE_MEASURE;
    }
    if (battery->millivolts < BATTERY_SHIP_MODE_MV) {
        /* Never ship mode while USB is present: it opens the BATFET and would
         * strand a device that is already being rescued (Â§3.2). */
        return battery->usb_present ? CYCLE_CHARGE_WAIT : CYCLE_LOW_BATTERY;
    }
    /* Between the two thresholds: coming up from empty means CHARGE WAIT, and
     * a cell on its way down keeps measuring until it crosses the lower one. */
    return battery->usb_present ? CYCLE_CHARGE_WAIT : CYCLE_MEASURE;
}

static void measure_once(void)
{
    s_measurement_cycles++;
    app_sample_t sample = {
        .sequence = ++s_measurements,
        /* The RTC clock, which keeps running through deep sleep. Without SNTP
         * its epoch is the last cold boot, which is enough: what gets published
         * is the age of the sample, not a wall-clock time (Â§5). */
        .taken_at_s = (uint32_t)time(NULL),
        .soil_mv = -1,
        .soil_percent = -1,
        .battery_mv = -1,
        /* Taken at the start of the wake by read_climate(), see there. */
        .has_soil_temp = s_climate.has_soil_temp,
        .soil_temp_centi_c = s_climate.soil_temp_centi_c,
        .has_air = s_climate.has_air,
        .air_temp_centi_c = s_climate.air.temperature_centi_c,
        .air_rh_centi_pct = s_climate.air.humidity_centi_pct,
    };

    show_status(RGB_STATUS_MEASURING);
    configure_charger();

    bq25186_charge_state_t charge_state = BQ25186_CHARGE_IDLE;
    bool charger_vin_good = false;
    const esp_err_t charge_err = bq25186_read_charge_state(&charge_state, &charger_vin_good);
    if (charge_err != ESP_OK) {
        ESP_LOGW(TAG, "could not read the charger state: %s", esp_err_to_name(charge_err));
    }
    sample.charging = bq25186_charge_state_is_charging(charge_state);

    /* Battery first: every other branch depends on the answer, and a
     * measurement taken on a collapsing rail is worse than no measurement
     * (product design Â§2). */
    battery_reading_t battery = {0};
    const esp_err_t battery_err = battery_read(&battery);
    bool battery_valid = battery_err == ESP_OK;
    if (battery_valid) {
        sample.battery_mv = battery.millivolts;
    } else {
        ESP_LOGW(TAG, "battery reading failed: %s", esp_err_to_name(battery_err));
    }
    sample.usb_present = battery_valid ? battery.usb_present : charger_vin_good;


    /* The charger's own VIN bit and the board's PGOOD pin should agree. When
     * they do not, one of them is not measuring what it is thought to measure -
     * worth a line rather than a silent preference for either. */
    if (battery_valid && charge_err == ESP_OK && battery.usb_present != charger_vin_good) {
        ESP_LOGW(TAG, "PGOOD pin says USB %s but the charger says %s",
                 battery.usb_present ? "present" : "absent",
                 charger_vin_good ? "present" : "absent");
    }

#if APP_FAKE_BATTERY_MV
    ESP_LOGW(TAG, "APP_FAKE_BATTERY_MV is set: reporting %d mV instead of the "
                  "measured %d mV", APP_FAKE_BATTERY_MV, sample.battery_mv);
    battery.millivolts = APP_FAKE_BATTERY_MV;
    sample.battery_mv = APP_FAKE_BATTERY_MV;
    battery_valid = true;
#endif
#if APP_FAKE_USB_ABSENT
    ESP_LOGW(TAG, "APP_FAKE_USB_ABSENT is set: the decision below believes VIN "
                  "is gone (it is %s)", sample.usb_present ? "present" : "absent");
    battery.usb_present = false;
    sample.usb_present = false;
#endif

    if (sample.usb_present) {
        app_power_time_reset(&s_power_time, esp_timer_get_time());
        s_measurement_cycles = 0;
        s_deep_sleep_wakes = 0;
        app_net_reset_wifi_sends();
    }

    const int runtime_hours = app_battery_runtime_update(
        &s_battery_runtime, sample.battery_mv, sample.usb_present, sample.taken_at_s,
        BATTERY_SHIP_MODE_MV);
    sample.has_battery_runtime = runtime_hours >= 0;
    sample.battery_runtime_hours = runtime_hours;

    const cycle_decision_t decision = decide(&battery, battery_valid, sample.usb_present);

    /* CHARGE WAIT measures too. On USB the charger feeds the system from VIN,
     * so the soil drive and the radio do not load the low cell - and without a
     * cell, rev 0.2.0's charger keeps cycling its output capacitor between
     * ~3.4 and 4.2 V, which lands in this band often enough that skipping it
     * would leave holes in the data of every board on a desk. */
    if (decision != CYCLE_LOW_BATTERY && decision != CYCLE_NO_BATTERY) {
        soil_reading_t soil = {0};
        const esp_err_t soil_err = soil_read(&soil);
        if (soil_err == ESP_OK) {
            sample.soil_mv = soil.millivolts;
            sample.soil_percent = soil.percent;
        } else {
            ESP_LOGW(TAG, "soil reading failed: %s", esp_err_to_name(soil_err));
        }
    }

    /* One line with everything, so scrolling the log is enough to follow what
     * the device did and why. Switched-off sensors say "off", failed ones "-". */
    char soil_t[12] = "-", air_t[12] = "-", air_rh[12] = "-";
    if (!app_settings()->soil_temperature) {
        snprintf(soil_t, sizeof(soil_t), "off");
    } else if (sample.has_soil_temp) {
        app_format_centi(soil_t, sizeof(soil_t), sample.soil_temp_centi_c);
    }
    if (!app_settings()->air) {
        snprintf(air_t, sizeof(air_t), "off");
        snprintf(air_rh, sizeof(air_rh), "off");
    } else if (sample.has_air) {
        app_format_centi(air_t, sizeof(air_t), sample.air_temp_centi_c);
        app_format_centi(air_rh, sizeof(air_rh), sample.air_rh_centi_pct);
    }
    ESP_LOGI(TAG, "#%" PRIu32 " %s  soil=%d mV (%d %%) %s C  air=%s C %s %%RH  "
                  "vbat=%d mV (%d %%)  usb=%d  charger=%s",
             sample.sequence, decision_name(decision), sample.soil_mv,
             sample.soil_percent, soil_t, air_t, air_rh, sample.battery_mv,
             app_battery_percent(sample.battery_mv, app_settings()->battery_empty_mv,
                                 app_settings()->battery_full_mv),
             sample.usb_present, bq25186_charge_state_name(charge_state));

    if (decision == CYCLE_LOW_BATTERY) {
        show_status(RGB_STATUS_BATTERY_LOW);

#if APP_ENABLE_NETWORK
        report_empty_battery();
#endif
        /* The screen goes up before ship mode, not after: ship mode opens the
         * BATFET and there is no "after" (product design Â§2). Whatever is on
         * the glass when the rail dies is what someone finds days later, so it
         * has to be the low-battery skull.
         *
         * It is also the most expensive thing this branch does - 21 s with the
         * panel rail up, on a cell that is already at the threshold. Worth it
         * once: app_display only redraws when the picture changes, so the
         * second and later low-battery cycles skip it and go straight to the
         * I2C write. */
        update_display(&sample, true);
#if APP_ALLOW_SHIP_MODE
        ESP_LOGW(TAG, "cell at %d mV with no USB - disconnecting the battery",
                 sample.battery_mv);

        /* Nothing after this line executes: the BATFET opens while the write is
         * still being acknowledged, and the system rail goes with it. */
        bq25186_enter_ship_mode();
#else
        ESP_LOGW(TAG, "cell at %d mV with no USB - the armed firmware would "
                      "disconnect the battery here; APP_ALLOW_SHIP_MODE is 0",
                 sample.battery_mv);
#endif
        return;
    }

    const bool reporting_cycle = s_force_report || is_reporting_cycle(sample.sequence);

    /* Buffered first, published second. The buffer is what makes a cycle with
     * no network cost nothing: the sample is in RTC memory either way, and the
     * next cycle that reaches the broker sends it along with the rest.
     *
     * Not on a device without a network (offline, or not set up): nothing
     * would ever empty the buffer, and it would only count drops. */
    if (app_settings_use_network()) {
        app_buffer_add(&sample);
    }

#if APP_ENABLE_NETWORK
    if (reporting_cycle && app_settings_use_network()) {
        const esp_err_t start_err = app_net_start();
        if (start_err != ESP_OK) {
            ESP_LOGW(TAG, "network not up (%s) - samples stay buffered",
                     esp_err_to_name(start_err));
        } else {
            app_device_status_t status = APP_DEVICE_STATUS_OK;
            if (!battery_valid) {
                status = APP_DEVICE_STATUS_BATTERY_UNKNOWN;
            } else if (sample.charging) {
                status = APP_DEVICE_STATUS_CHARGING;
            } else if (decision == CYCLE_CHARGE_WAIT) {
                status = APP_DEVICE_STATUS_BATTERY_LOW;
            }
            const esp_err_t status_err = app_net_publish_status(status);
            if (status_err != ESP_OK) {
                ESP_LOGW(TAG, "device status not delivered: %s", esp_err_to_name(status_err));
            }

            /* Static because the main task's stack cannot hold this bundle. */
            static app_sample_t bundle[APP_BUFFER_SLOTS];
            size_t count = 0;
            for (const app_sample_t *sample_at = app_buffer_at(0); sample_at != NULL;
                 sample_at = app_buffer_at(count)) {
                bundle[count++] = *sample_at;
            }

            const uint64_t awake_s = app_power_time_awake_us(&s_power_time,
                                                             esp_timer_get_time()) / 1000000;
            const uint64_t deep_sleep_s = s_power_time.asleep_us / 1000000;
            const esp_err_t err = status_err == ESP_ERR_INVALID_STATE
                                      ? status_err : app_net_publish(bundle, count,
                                                                     s_measurement_cycles,
                                                                     s_deep_sleep_wakes,
                                                                     awake_s, deep_sleep_s);
            if (err == ESP_OK) {
                /* Failed publishes leave the samples for the next cycle. */
                app_buffer_clear();
            } else if (err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "publish failed: %s - %u samples stay buffered",
                         esp_err_to_name(err), (unsigned)count);
            }
        }

        stop_network();
    }
#endif

    /* Last, and after the publish, because it is the only step that can be
     * skipped without losing data - and because it is by far the slowest
     * (product design Â§2).
     *
     * Only on a reporting cycle, and app_display still redraws only when the
     * picture would differ. Both gates are needed: the change test alone lets
     * ADC noise of one percentage point trigger a refresh on nearly every wake,
     * and at roughly 0.1 mAh per 21-second refresh, 288 wakes a day would come
     * to something like 29 mAh - more than everything else on this board put
     * together. The display is not the reason the cell goes flat. */
    if (reporting_cycle) {
        update_display(&sample, false);
    }

    /* The LED says what the board is doing between measurements. It costs real
     * current and comes off the budget once deep sleep lands - for bench work
     * it is the fastest way to see the state from across the room. */
    show_status(sample.charging ? RGB_STATUS_CHARGING : RGB_STATUS_OFF);
}

/* Reads the charger's latched flags - the one place in the application that
 * does, because STAT1[2:0] and FLAG0 clear on read and a second reader would
 * see zeros (hardware-info.md Â§4.4). Runs on every boot, so a flag latched
 * while the board was awake for another reason is consumed by the next wake
 * rather than left to look like a fresh event forever.
 *
 * Returns true if K3 was pressed. Everything else is only logged: the charger
 * acts on its own faults, and what the firmware does about the battery is
 * decided from the voltage, not from these flags.
 *
 * K3 sits on TS/MR, so a press first looks like a TS fault: TS_FAULT latches
 * and /INT pulses the moment the button goes down, and WAKE1 only follows
 * ~280 ms later. A wake on that first pulse reads the flags before WAKE1
 * exists, so TS_FAULT and a TS_STAT of "suspended" count as a press too.
 * A real thermistor fault would be reported as a press as well - on a sensor
 * that lives indoors that costs one extra publish, while missing the first
 * pulse would make the button look dead. */
static bool read_charger_events(void)
{
    bq25186_status_t status = {0};
    const esp_err_t err = bq25186_read_status(&status);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not read the charger flags: %s", esp_err_to_name(err));
        return false;
    }

    const bool wake_flag =
        status.stat1 & (BQ25186_STAT1_WAKE1_FLAG | BQ25186_STAT1_WAKE2_FLAG);
    const bool ts_held =
        (status.stat1 & BQ25186_STAT1_TS_STAT_MASK) == BQ25186_STAT1_TS_STAT_SUSPEND;
    const bool ts_fault = status.flag0 & BQ25186_FLAG0_TS_FAULT;
    const bool button = wake_flag || ts_held || ts_fault;
    if (button) {
        ESP_LOGI(TAG, "K3 pressed (STAT1 0x%02X FLAG0 0x%02X: WAKE1=%d WAKE2=%d "
                      "TS held=%d TS fault=%d)",
                 status.stat1, status.flag0,
                 !!(status.stat1 & BQ25186_STAT1_WAKE1_FLAG),
                 !!(status.stat1 & BQ25186_STAT1_WAKE2_FLAG), ts_held, ts_fault);
    }
    if (status.flag0 != 0) {
        ESP_LOGI(TAG, "charger events since the last wake: FLAG0 0x%02X", status.flag0);
    }
    return button;
}

/* Everything that has to be true before the chip stops running. Never returns.
 *
 * keep_schedule: sleep only until the measurement that was already due, rather
 * than a full interval from now. For wakes that did not measure.
 *
 * The order matters: the LED goes dark and loses its supply before its
 * peripheral is released, and the wake sources are armed last so nothing can
 * wake the chip while the rails are still being put away. */
static void enter_deep_sleep(bool keep_schedule)
{
    /* rgb_deinit() drives the data line low and opens Q3, so the LED is
     * unpowered rather than merely dark. */
    rgb_off();
    rgb_deinit();

    /* Nothing else needs a held pin. The panel rail is already down -
     * app_display powers it off after every refresh, and the image stays on
     * the glass by itself. The P-FET switches (panel, LED) have 100 kOhm
     * pull-ups on their gates and BAT_MEAS_EN a pull-down, so all of them are
     * off the moment the pads go high-impedance. The soil drive was stopped
     * low after the reading, and /CE is the board's pull-down's business since
     * rev 0.2.0: charging continues through sleep whenever VIN is there. */

    /* The range check also catches a schedule that the RTC clock no longer
     * matches - it restarts at a cold boot, the RTC variable only usually
     * does too. */
    const uint32_t now = (uint32_t)time(NULL);
    if (!keep_schedule || s_next_measurement_s <= now ||
        s_next_measurement_s - now > app_settings()->interval_s) {
        s_next_measurement_s = now + app_settings()->interval_s;
    }
    const uint32_t sleep_s = s_next_measurement_s - now;
    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup((uint64_t)sleep_s * 1000000ULL));

    /* K3 sits on the charger's TS/MR pin, not on a GPIO; the charger reports
     * the press as a 128 us low pulse on /INT, which is why /INT moved to
     * GPIO2, an LP GPIO, in rev 0.2.0. The 10 kOhm pull-up on the board keeps
     * the line high through sleep.
     *
     * A line that is already low would wake the chip at once and every time
     * after - the boot loop that flattens a cell overnight. /INT only pulses,
     * so low here means something is wrong; the timer alone still wakes. */
    bool button_wake = false;
    if (gpio_get_level(PIN_CHARGER_INT) == 0) {
        ESP_LOGW(TAG, "/INT is low before sleep - K3 wake disabled for this cycle");
    } else {
        const esp_err_t err = charger_wakeup_arm();
        if (err == ESP_OK) {
            button_wake = true;
            ESP_LOGI(TAG, "/INT wake armed via %s",
                     CHARGER_INT_USE_LP_CORE ? "LP core" : "EXT1 (100 nF required)");
        } else {
            ESP_LOGW(TAG, "could not arm the K3 wake: %s", esp_err_to_name(err));
        }
    }

    ESP_LOGI(TAG, "sleeping %" PRIu32 " s%s | this cycle: %s | so far: /INT woke %" PRIu32
                  "x, K3 seen %" PRIu32 "x",
             sleep_s, button_wake ? ", K3 wakes earlier" : "", s_wake_reason, s_int_wakes,
             s_k3_presses);
    app_power_time_sleep(&s_power_time, esp_rtc_get_time_us(), esp_timer_get_time());
    esp_deep_sleep_start();
}

static void measure_task(void *arg)
{
    while (1) {
        /* The bench loop never sleeps, so the board is warm and the air
         * reading high by a few degrees - expected here, not a fault. */
        read_climate();
        measure_once();
        vTaskDelay(pdMS_TO_TICKS(app_settings()->interval_s * 1000));
    }
}

#if APP_SOIL_TEST_MODE
static void soil_test_task(void *arg)
{
    int min_mv = INT_MAX;
    int max_mv = INT_MIN;
    int64_t sum_mv = 0;
    int count = 0;
    TickType_t wake = xTaskGetTickCount();
    // Back-dated so the first pass publishes at once rather than after a minute.
    TickType_t last_publish = wake - pdMS_TO_TICKS(SOIL_TEST_PUBLISH_MS);

    while (1) {
        soil_reading_t reading = {0};
        const esp_err_t err = soil_read(&reading);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "soil test: %d mV (%d %%)", reading.millivolts, reading.percent);
            min_mv = MIN(min_mv, reading.millivolts);
            max_mv = MAX(max_mv, reading.millivolts);
            sum_mv += reading.millivolts;
            count++;
        } else {
            ESP_LOGW(TAG, "soil test: reading failed: %s", esp_err_to_name(err));
        }

        if (xTaskGetTickCount() - last_publish >= pdMS_TO_TICKS(SOIL_TEST_PUBLISH_MS)) {
            last_publish = xTaskGetTickCount();
            if (count > 0) {
                ESP_LOGI(TAG, "soil test, last %d readings: min %d  max %d  mean %d mV "
                              "(spread %d mV) | calibration dry %" PRId32 " wet %" PRId32 " mV",
                         count, min_mv, max_mv, (int)(sum_mv / count), max_mv - min_mv,
                         app_settings()->soil_dry_mv, app_settings()->soil_wet_mv);
            }
            min_mv = INT_MAX;
            max_mv = INT_MIN;
            sum_mv = 0;
            count = 0;

            read_climate();
            s_force_report = true; // publish this one, whatever the divisor says
            measure_once();
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(SOIL_TEST_LOG_MS));
    }
}
#endif

/* Set just before the restart that ends a setup session, read by the boot
 * after it. RTC_NOINIT rather than RTC_DATA: the bootloader reloads RTC data
 * on every reset that is not a deep-sleep wake, a software restart included,
 * so an RTC_DATA flag would be gone by the time anyone looked. NOINIT memory
 * holds garbage after power-on, which is why the flag is a magic number and
 * not a bool. */
#define SETUP_DONE_MAGIC 0x5e7a9d01u
static RTC_NOINIT_ATTR uint32_t s_setup_done_magic;

/* The way back into setup on a configured device (product design Â§8.1): K3
 * wakes the board, then K2 held for SETUP_K2_HOLD_MS starts setup. Two short
 * K2 presses instead show the settings on the screen for SETTINGS_SHOW_MS.
 * K2 alone cannot do either - GPIO9 cannot wake deep sleep, and held at
 * power-on it is the download-mode strap - so the window only exists after a
 * K3 press, and a timer wake never pays for it.
 *
 * The window is the time for the first press to *begin*; the hold or the
 * second press may run past it. 3 s each: long enough to find the side button
 * after pressing K3, and a hold long enough that brushing K2 while handling
 * the pot does nothing. A press up to SETUP_K2_CLICK_MS is a click; the second
 * one has to start within SETUP_K2_GAP_MS of the first being released. A
 * release between a click and the full hold does nothing, as before. */
#define SETUP_WINDOW_MS  3000
#define SETUP_K2_HOLD_MS 3000
#define SETUP_K2_CLICK_MS 700
#define SETUP_K2_GAP_MS  700
#define SETUP_K2_POLL_MS 20   // the 10k/100 nF on the board already debounces
#define SETUP_BLINK_MS   250

/* Counted from the moment the screen is drawn, so a 21-second colour refresh
 * does not eat into the reading time. */
#define SETTINGS_SHOW_MS (60 * 1000)
#define SETTINGS_K2_TASK_STACK 2048

typedef enum {
    K2_NONE,
    K2_HOLD,         // held for SETUP_K2_HOLD_MS: setup mode
    K2_DOUBLE_PRESS, // two clicks: the settings screen
} k2_gesture_t;

static bool k2_down(void)
{
    return gpio_get_level(PIN_USER_BUTTON) == 0; // active low
}

/* Polls until K2 is `down`, for at most timeout_ms. Returns how long that
 * took, or -1 if it never happened. `blink` blinks the LED blue meanwhile. */
static int k2_wait_for(bool down, int timeout_ms, bool blink)
{
    for (int t = 0; t < timeout_ms; t += SETUP_K2_POLL_MS) {
        if (k2_down() == down) {
            return t;
        }
        if (blink) {
            const bool on = (t / SETUP_BLINK_MS) % 2 == 0;
            rgb_set(0, 0, on ? 255 : 0);
        }
        vTaskDelay(pdMS_TO_TICKS(SETUP_K2_POLL_MS));
    }
    return -1;
}

/* Blinking blue: "press K2 now". Steady blue: "K2 seen". Setup mode itself is
 * steady blue too, so a held button runs straight into it with no change of
 * colour - the LED only goes dark if the gesture came to nothing, or once the
 * settings screen takes over. */
static k2_gesture_t read_k2_gesture(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_USER_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, // redundant with the board's 10k, harmless
    };
    if (gpio_config(&io) != ESP_OK) {
        ESP_LOGW(TAG, "K2 input not configured - no setup window");
        return K2_NONE;
    }

    ESP_LOGI(TAG, "setup window: hold K2 for %d s to start setup, or press it twice to "
                  "show the settings, within %d s",
             SETUP_K2_HOLD_MS / 1000, SETUP_WINDOW_MS / 1000);
    if (k2_wait_for(true, SETUP_WINDOW_MS, true) < 0) {
        rgb_off();
        ESP_LOGI(TAG, "setup window closed, K2 not pressed");
        return K2_NONE;
    }

    rgb_set(0, 0, 255);
    const int held = k2_wait_for(false, SETUP_K2_HOLD_MS, false);
    if (held < 0) {
        return K2_HOLD;
    }
    if (held > SETUP_K2_CLICK_MS) {
        rgb_off();
        ESP_LOGI(TAG, "K2 released after %d ms - neither a click nor a hold, carrying on",
                 held);
        return K2_NONE;
    }
    if (k2_wait_for(true, SETUP_K2_GAP_MS, false) < 0) {
        rgb_off();
        ESP_LOGI(TAG, "one K2 click only - carrying on");
        return K2_NONE;
    }
    rgb_off();
    return K2_DOUBLE_PRESS;
}

/* Polls K2 for the close press while the main task is blocked in a refresh,
 * so a press during the colour panel's 21 s is not lost. setup_button_update()
 * ignores the second click that opened the screen until it is released. */
static void settings_k2_task(void *arg)
{
    TaskHandle_t owner = arg;
    setup_button_t button = {0};
    while (!setup_button_update(&button, k2_down())) {
        vTaskDelay(pdMS_TO_TICKS(SETUP_K2_POLL_MS));
    }
    xTaskNotifyGive(owner);
    /* The owner deletes this task; it must not return. */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* Settings on the glass for a minute, or until K2, then back to the caller,
 * which runs the normal cycle: no restart, nothing changes, and the cycle's
 * own redraw puts the reading back. */
static void show_settings_for_a_while(void)
{
    ESP_LOGI(TAG, "K3 then K2 twice - showing the settings for %d s", SETTINGS_SHOW_MS / 1000);
    TaskHandle_t button_task = NULL;
    if (xTaskCreate(settings_k2_task, "settings_k2", SETTINGS_K2_TASK_STACK,
                    xTaskGetCurrentTaskHandle(), MEASURE_TASK_PRIO,
                    &button_task) != pdPASS) {
        ESP_LOGW(TAG, "could not start the K2 monitor - the screen stays the full time");
    }
    if (app_display_show_settings() != ESP_OK) {
        /* Nothing to look at, so nothing to wait for. */
        if (button_task != NULL) {
            vTaskDelete(button_task);
        }
        return;
    }
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SETTINGS_SHOW_MS)) > 0) {
        ESP_LOGI(TAG, "K2 pressed - settings screen closed");
    } else {
        ESP_LOGI(TAG, "settings screen timed out");
    }
    if (button_task != NULL) {
        vTaskDelete(button_task);
    }
}

/* Setup mode starts in three cases (product design Â§8.1):
 *   - K3, then K2 held: on any device, configured or not
 *     (K3, then K2 twice shows the settings instead, and carries on);
 *   - a boot that is not a deep-sleep wake on a device that is not configured;
 *   - the same boot with APP_DEBUG_FORCE_SETUP.
 * Never by itself on a timer wake: an unconfigured device on a cell would
 * otherwise bring up a 100 mA access point every five minutes.
 *
 * It does not return when it runs. Saved or timed out, the device restarts:
 * saved, so the new settings take effect from a clean boot; timed out, so the
 * normal cycle runs once from the top and goes to sleep. A timeout changes
 * nothing in NVS - the settings in force before the session stay in force.
 * The restart after a session skips setup once, or APP_DEBUG_FORCE_SETUP
 * would loop forever. */
static void run_setup_if_due(bool deep_sleep_wake, bool k3_pressed)
{
    if (!deep_sleep_wake && s_setup_done_magic == SETUP_DONE_MAGIC) {
        s_setup_done_magic = 0;
        ESP_LOGI(TAG, "back from setup mode - normal cycle");
        return;
    }
    const k2_gesture_t gesture = k3_pressed ? read_k2_gesture() : K2_NONE;
    if (gesture == K2_DOUBLE_PRESS) {
        show_settings_for_a_while();
        return;
    }
    const char *why;
    if (gesture == K2_HOLD) {
        why = "K3 then K2";
    } else if (deep_sleep_wake) {
        return;
    } else if (APP_DEBUG_FORCE_SETUP) {
        why = "APP_DEBUG_FORCE_SETUP is 1";
    } else if (!app_settings_is_configured()) {
        why = "not configured";
    } else {
        return;
    }
    ESP_LOGW(TAG, "%s - starting setup mode", why);

    /* Blue while the access point is up: the one state in which the LED's
     * current is irrelevant next to the radio's. */
    rgb_set(0, 0, 255);
    const app_setup_result_t result = app_setup_run(APP_SETUP_SESSION_MS);
    rgb_off();

    switch (result) {
    case APP_SETUP_SAVED:
        ESP_LOGI(TAG, "settings saved - restarting");
        break;
    case APP_SETUP_TIMED_OUT:
        ESP_LOGI(TAG, "setup timed out, settings unchanged - restarting into the normal cycle");
        break;
    case APP_SETUP_CANCELLED:
        ESP_LOGI(TAG, "setup cancelled, settings unchanged - restarting into the normal cycle");
        break;
    case APP_SETUP_FAILED:
        ESP_LOGE(TAG, "setup mode failed - restarting into the normal cycle");
        break;
    }
    s_setup_done_magic = SETUP_DONE_MAGIC;
    esp_restart();
}

/* Cold boot, timer or /INT, for the log - and because they are not
 * interchangeable: a cold boot means RTC memory was just zeroed, so the screen
 * gets a full refresh and the discovery configuration goes out again. Those
 * decisions read the RTC variables rather than this cause, which is the same
 * information from the side that actually matters. Whether an /INT wake was
 * K3 or the charger is only known once the charger has been asked.
 *
 * The bitmap API, not esp_sleep_get_wakeup_cause(): that one is deprecated in
 * IDF 6.0 because it can only report one source when several fire together. */
static const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external pin";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB peripheral";
    case ESP_RST_JTAG:      return "JTAG";
    case ESP_RST_EFUSE:     return "efuse";
    case ESP_RST_PWR_GLITCH: return "power glitch";
    case ESP_RST_CPU_LOCKUP: return "CPU lockup";
    default:                return "unknown";
    }
}

/* esp_sleep_get_wakeup_causes() does not separate a cold boot from any other
 * reset: everything that is not a deep-sleep wake comes back as
 * BIT(ESP_SLEEP_WAKEUP_UNDEFINED). The reset reason does, and a reset that is
 * not power-on keeps RTC memory - so the counters carry on even though the
 * chip never slept its way here. */
static void log_boot_reason(esp_reset_reason_t reset, uint32_t causes)
{
    if (reset != ESP_RST_DEEPSLEEP) {
        ESP_LOGW(TAG, "reset, not a wake: %s (reset reason %d), measurement #%" PRIu32
                      " coming up",
                 reset_reason_name(reset), (int)reset, s_measurements + 1);
    } else if (causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) {
        ESP_LOGI(TAG, "woke from deep sleep on the timer, measurement #%" PRIu32
                      " coming up (causes 0x%" PRIx32 ")",
                 s_measurements + 1, causes);
    } else {
        ESP_LOGI(TAG, "woke from deep sleep on /INT - K3 or a charger event "
                      "(causes 0x%" PRIx32 ")",
                 causes);
    }
}

void app_run(void)
{
    const esp_reset_reason_t reset_reason = esp_reset_reason();
    if (reset_reason == ESP_RST_DEEPSLEEP) {
        s_deep_sleep_wakes++;
    }
    const uint64_t awake_us = esp_timer_get_time();
    const uint64_t rtc_us = esp_rtc_get_time_us();
    if (!app_power_time_wake(&s_power_time, reset_reason == ESP_RST_DEEPSLEEP,
                             rtc_us, awake_us)) {
        ESP_LOGW(TAG, "last deep-sleep duration unavailable: missing or invalid RTC timing");
    }
    const uint32_t wake_causes = esp_sleep_get_wakeup_causes();
    /* Stop an LP wake program before the debug delay or any GPIO users. */
    const esp_err_t wake_release_err = charger_wakeup_release();
    if (wake_release_err != ESP_OK) {
        ESP_LOGE(TAG, "could not release /INT wake: %s", esp_err_to_name(wake_release_err));
    }
#if APP_DEBUG_WAIT_FOR_MONITOR_MS
    vTaskDelay(pdMS_TO_TICKS(APP_DEBUG_WAIT_FOR_MONITOR_MS));
#endif
    ESP_LOGI(TAG, "soil sensor firmware, application build");
    log_boot_reason(reset_reason, wake_causes);
    /* NVS before the settings, the settings before the drivers: which optional
     * sensors to bring up, the calibration and the charge current are all
     * settings now. A failed NVS is not fatal - app_settings falls back to the
     * compiled values, which is a working device. */
    const esp_err_t nvs_err = init_nvs();
    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s - running on compiled settings",
                 esp_err_to_name(nvs_err));
    }
    app_settings_load();
    ESP_LOGI(TAG, "measuring every %" PRIu32 " s, publishing every %" PRIu32
                  " measurements, charge current %" PRIu32 " mA%s",
             app_settings()->interval_s, app_settings()->publish_every,
             app_settings_charge_current_ma(),
             app_settings()->battery_confirmed ? "" : " (safe default - battery not set in setup)");

    const esp_err_t err = init_drivers();
    if (err != ESP_OK) {
        /* Deliberately not ESP_ERROR_CHECK: that aborts, abort means reboot,
         * and a reboot loop on a battery is a flat cell in a few days with
         * nobody watching (firmware-architecture.md Â§5). Fault colour, and the
         * log says what failed. */
        ESP_LOGE(TAG, "driver bring-up failed: %s - not measuring",
                 esp_err_to_name(err));
        rgb_set_status(RGB_STATUS_FAULT);
        if (app_settings()->deep_sleep) {
            /* Sleep anyway. Sitting here awake with a fault would drain the cell
             * faster than trying again in five minutes, and the next cycle is a
             * fresh boot - which is the cheapest recovery attempt available. */
            enter_deep_sleep(false);
        }
        return;
    }

    s_force_report = read_charger_events();
#if APP_K3_FEEDBACK_LED
    if (s_force_report) {
        const esp_err_t led_err = rgb_set(0, 255, 0);
        ESP_LOGI(TAG, "K3 feedback: LED green for %d ms (%s)", APP_K3_FEEDBACK_MS,
                 esp_err_to_name(led_err));
        vTaskDelay(pdMS_TO_TICKS(APP_K3_FEEDBACK_MS));
    }
#endif

    run_setup_if_due(reset_reason == ESP_RST_DEEPSLEEP, s_force_report);

    /* Only two wake sources are ever armed, the timer and /INT, so a
     * deep-sleep wake that is not the timer is /INT - whatever the cause
     * bitmap says. It says little: measured on rev 0.2.0, a 128 us pulse that
     * did not wake left EXT1 set next to TIMER, and the stretched pulse
     * (100 nF on /INT) that did wake left no cause bit at all (0x1,
     * UNDEFINED), presumably because the pulse is over before the PMU latches
     * it. So TIMER wins, and the absence of TIMER is the /INT wake. */
    const bool slept = reset_reason == ESP_RST_DEEPSLEEP;
    const bool timer_wake = slept && (wake_causes & BIT(ESP_SLEEP_WAKEUP_TIMER));
    const bool int_wake = slept && !timer_wake;
    if (int_wake) {
        s_int_wakes++;
    }
    if (s_force_report) {
        s_k3_presses++;
    }
    if (!slept) {
        /* Static strings only: s_wake_reason is printed later, after this
         * frame's locals are gone. */
        s_wake_reason = s_force_report ? "reset, not a wake (K3 flag latched)"
                                       : "reset, not a wake";
    } else if (int_wake) {
        s_wake_reason = s_force_report ? "K3 via /INT" : "/INT, charger event";
    } else {
        s_wake_reason = s_force_report ? "timer, K3 latched - the /INT pulse did not wake"
                                       : "timer";
    }

#if APP_SOIL_TEST_MODE
    ESP_LOGW(TAG, "APP_SOIL_TEST_MODE is 1 - no sleep, soil every %d s, publish every %d s, "
                  "screen not redrawn",
             SOIL_TEST_LOG_MS / 1000, SOIL_TEST_PUBLISH_MS / 1000);
    xTaskCreate(soil_test_task, "soil_test", MEASURE_TASK_STACK, NULL, MEASURE_TASK_PRIO,
                NULL);
    return;
#endif

    if (app_settings()->deep_sleep) {
        /* /INT also pulses for charger events - USB plugged or pulled, a fault.
         * Those are logged above and are not worth a measurement: back to sleep
         * until the one that was already due. */

        const bool int_only = int_wake;
        if (int_only && !s_force_report) {
            ESP_LOGI(TAG, "/INT without a K3 press - charger event, not measuring");
            enter_deep_sleep(true);
        }

        /* Read the air before the radio or panel warm the board. */
        read_climate();
        measure_once();
        enter_deep_sleep(false);
    }

    xTaskCreate(measure_task, "measure", MEASURE_TASK_STACK, NULL, MEASURE_TASK_PRIO,
                NULL);

    /* Returns; FreeRTOS deletes the main task and the measure task keeps
     * running. */
}
