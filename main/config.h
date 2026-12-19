/* Board configuration for the Soil Sensor, KiCad project rev 0.2.0.
 *
 * Single source of truth for pin assignment and system-wide constants.
 * Pin map from docs/hardware/hw-v0.2.0/FIRMWARE_CHANGES_v0.1.0_to_v0.2.0.md,
 * cross-checked against the rev 0.2.0 netlist. docs/hardware/hardware-info.md
 * still describes rev 0.1.0 and gets its 0.2.0 pass once bring-up has
 * confirmed the board. Rev 0.1.0 boards are no longer supported by this file -
 * their pin map is in git history. Drivers under components/ stay
 * board-agnostic and receive these values through their init structs.
 *
 * What is NOT here: the switches that decide how the firmware behaves rather
 * than what the board is. They sit in one block at the top of
 * main/app/app_run.c - deep sleep on or off, ship mode armed, the radio, and
 * the bench overrides that fake a flat cell. This file answers "what is
 * wired where and at which voltage"; that block answers "what does the
 * firmware do with it". The charger wake method below is a board assembly
 * choice: it must match whether the /INT pulse-stretching capacitor is fitted.
 */
#pragma once

/* --- E-ink display, SPI (CON1) ------------------------------------------ */
/* BUSY moved off GPIO2 in rev 0.2.0 to free that LP GPIO for the charger's
 * /INT. GPIO17 is UART0 RX by default - harmless as long as the console stays
 * on USB-Serial-JTAG. */
#define PIN_EPD_BUSY       17   // input
#define PIN_EPD_RST         3   // output
#define PIN_EPD_DC          4   // output
#define PIN_EPD_CS          5   // output
#define PIN_EPD_CLK         6   // SPI SCLK
#define PIN_EPD_MOSI        7   // SPI MOSI, display is write-only
#define PIN_EPD_POWER      23   // load switch for the display rail (AO3401A)

/* Which of the three supported panels is fitted is a build-time choice and
 * lives in components/eink/include/eink_panel.h - it decides which controller
 * driver is compiled, so it cannot come from here. */

/* SPI2 is the only general-purpose SPI host on the C6, and the display is the
 * only device on it. Expanded at the point of use, so config.h stays free of
 * ESP-IDF headers. */
#define EPD_SPI_HOST        SPI2_HOST

/* AO3401A is a P-FET high-side switch: the gate goes to GND to conduct.
 * Confirmed against the schematic. */
#define EPD_POWER_ACTIVE_LOW 1

/* --- Soil moisture, on-board electrode ----------------------------------- */
/* Rev 0.2.0 replaced the external probe on CON2 with an electrode in the
 * spike: a square wave on PIN_SOIL_PWM drives R4 (10k) into the electrode's
 * capacitance to the soil, and a peak detector (BAT46 + 1 nF || 1 MOhm) turns
 * what is left of the amplitude into a DC level on PIN_SOIL_MEAS. Wetter soil
 * means more capacitance and a lower voltage. Idle level of the PWM pin is
 * low, so the detector discharges and nothing flows between measurements.
 *
 * Numbers from the rev 0.2.0 bring-up sweep (docs/hardware/hw-v0.2.0/
 * bringup-v0.2.0.md §6). The output never falls below ~1.6 V: fully
 * attenuated, the detector still sees the square wave's mean. */
#define PIN_SOIL_MEAS       1   // ADC1 channel 1, peak detector output
#define PIN_SOIL_PWM       14   // square wave to the electrode, low when idle

/* 500 and 700 kHz gave the same air-to-hand swing (~440 mV); 500 kHz leaves
 * ~200 mV more headroom above the 1.6 V floor, which wet soil will need.
 * Tentative until the electrode has been in dry and wet soil. */
#define SOIL_PWM_FREQ_HZ            500000

/* The soil driver borrows an LEDC timer and channel; assigned here so a
 * second LEDC user cannot be handed the same pair. Expanded at the point of
 * use, so config.h stays free of ESP-IDF headers. */
#define SOIL_LEDC_TIMER             LEDC_TIMER_0
#define SOIL_LEDC_CHANNEL           LEDC_CHANNEL_0

/* The value the bring-up measured with: the detector's tau is 1 ms, so 30 ms
 * is generous - shorten only after measuring that the reading does not
 * move. */
#define SOIL_SETTLE_MS              30
#define SOIL_ADC_SAMPLES            32      // averaged per reading

/* Two-point calibration, docs/product-design.md §7. The output falls as the
 * soil gets wetter, so dry has to be the larger number - soil_init() rejects
 * the other order rather than reporting a percentage derived from a negative
 * span.
 *
 * Dry is the electrode in air at 500 kHz (2786 mV, ±2 mV over ten rounds),
 * rounded up so air reads 0 %. Wet is a PLACEHOLDER: a hand gripping the
 * spike gave ~2350 mV, wet soil will be lower, the floor is ~1.6 V; 1800 mV
 * is a guess between them. Replace both with readings in dry and in
 * saturated soil at working depth. Both ends are clamped.
 *
 * 1000 mV of span is 10 mV per percent, five times the air noise. */
#define SOIL_CALIBRATION_DRY_MV     2800
#define SOIL_CALIBRATION_WET_MV     1800

/* When the screen stops being black and starts being yellow, then red. These
 * are about the plant, not about the display, which is why they live here and
 * the panel only ever sees "ok / warn / alert".
 *
 * Both inherit the calibration's uncertainty: while the wet point above is a
 * placeholder, so is the meaning of "20 %". Worth re-picking once the probe has
 * been in water - the colour logic itself does not change. */
#define SOIL_WARN_PERCENT           40      // drying out
#define SOIL_ALERT_PERCENT          20      // water it now

/* How far the reading has to move before the screen is worth rewriting. One
 * percent is 10 mV on this scale - above the noise in air, but the reading
 * also moves with how firmly the soil packs around the spike - so without a
 * step here the displayed value would jitter by a point and every jitter
 * would cost a full panel refresh. Two points is still finer than anyone reads
 * off a plant pot. Crossing a colour threshold redraws regardless. */
#define SOIL_DISPLAY_STEP_PERCENT   2

/* --- Battery / charger BQ25186 ------------------------------------------- */
#define PIN_I2C_SDA        18
#define PIN_I2C_SCL        19
/* /INT moved from GPIO20 to GPIO2 in rev 0.2.0: GPIO2 is an LP GPIO, so the
 * charger - and through its TS/MR pin the K3 button - can wake the chip from
 * deep sleep. GPIO20 now only reaches solder pad H4. */
#define PIN_CHARGER_INT     2   // input, active low, 10k pull-up on the board
/* 1: LP core catches the short /INT pulse without board rework.
 * 0: EXT1 wake requires 100 nF from /INT to GND to stretch the pulse.
 * Applies to both the application and the bring-up sleep test. */
#define CHARGER_INT_USE_LP_CORE 1
#if CHARGER_INT_USE_LP_CORE != 0 && CHARGER_INT_USE_LP_CORE != 1
#error "CHARGER_INT_USE_LP_CORE must be 0 or 1"
#endif
#define PIN_CHARGE_EN      21   // /CE, 10k pull-DOWN on the board since rev 0.2.0
#define PIN_POWER_GOOD     22   // input, 10k pull-up on the board
#define PIN_BAT_MEAS        0   // ADC input, behind the divider
#define PIN_BAT_MEAS_EN    16   // BSS138, assert only while reading

/* INT and POWER_GOOD carry 10 kOhm pull-ups, so the ESP32's internal ones are
 * redundant there. BAT_MEAS_EN has a pull-down
 * instead: the divider stays disconnected while the MCU sleeps or is in reset,
 * and only a driven high connects it. */
#define BAT_MEAS_EN_ACTIVE_HIGH 1

/* CHARGE_EN is the charger's /CE pin: low (or floating) enables charging while
 * VIN is valid, high disables it, and it has no effect at all without VIN.
 *
 * Rev 0.1.0 had a 10 kOhm pull-up here, which disabled charging until firmware
 * drove the pin low. Rev 0.2.0 fits a 10 kOhm pull-down (R23) instead, so the
 * board charges with no firmware at all and the pin can simply be left as an
 * input. The cost has moved to the other level: driving it HIGH to stop
 * charging now draws VSYS/10k, about 330 uA - fine with USB present, never on
 * battery. */
#define CHARGE_EN_ACTIVE_LOW 1

/* --- RGB status LED ------------------------------------------------------ */
/* SK6812MINI-HS, WS2812-compatible single-wire protocol, GRB byte order.
 *
 * Rev 0.2.0 puts the LED's supply behind P-FET Q3, so a dark LED costs nothing
 * in sleep instead of the part's own idle current. The gate (GPIO8) has a
 * 100 kOhm pull-up to 3.3 V: the LED is off whenever the pin floats - reset,
 * deep sleep - and GPIO8, a strapping pin, sits at the high level it needs at
 * reset. Data moved to GPIO15 and lost its pull-up; it has to be low whenever
 * the LED is unpowered, or the LED is back-fed through DIN. */
#define PIN_RGB_DIN        15
#define PIN_RGB_POWER       8
#define RGB_POWER_ACTIVE_LOW 1

/* Rev 0.1.0 had a plain status LED on GPIO17 and two hardwired indicators.
 * All three are gone in rev 0.2.0; GPIO17 is the e-ink BUSY input now. */

/* --- Buttons ------------------------------------------------------------- */
/* K2, side button. Strapping pin: held low at reset it still enters download
 * mode. Not an LP GPIO, so it can wake light sleep but not deep sleep - deep
 * sleep wakes through K3, which sits on the charger's TS/MR pin and reports
 * through PIN_CHARGER_INT. */
#define PIN_USER_BUTTON     9   // active low, 10k pull-up + 100 nF on the board

/* --- I2C ----------------------------------------------------------------- */
/* Three devices on one bus since rev 0.2.0, no address conflicts. */
#define I2C_CLK_HZ          100000  // 100 kHz while bringing the bus up
#define BQ25186_I2C_ADDR    0x6A
#define TMP112_I2C_ADDR     0x48    // soil temperature, spike tip (ADD0 = GND)
#define AHT20_I2C_ADDR      0x38    // air temperature / humidity

/* --- Optional sensors ---------------------------------------------------- */
/* Defaults only: main/app/app_settings.c starts from these, and setup mode will
 * override them from NVS. Off means not read, not published and removed from
 * Home Assistant - for a board without the spike, or a user who does not want
 * the entities. A sensor that is on but does not answer reports null instead
 * of stopping the cycle. */
#define DEFAULT_SENSOR_SOIL_TEMPERATURE 1   // TMP112 at the spike tip
#define DEFAULT_SENSOR_AIR              1   // AHT20, temperature + humidity
/* Climate row on the screen. Off, or with both climate sensors off, the screen
 * keeps the original layout with the larger moisture number. */
#define DEFAULT_SCREEN_CLIMATE          1
#define DEFAULT_SCREEN_BATTERY_RUNTIME  1   // estimated time beside the battery icon
/* Status LED: 0 off, 1 warnings only (low battery, fault), 2 every state
 * (app_led_mode_t). Every state is what this firmware always did; on a cell
 * it costs a few mA for the second or so each wake is awake. Button feedback
 * - K3 green, the K2 window, blue in setup - shows in every mode: someone
 * pressing a button needs to see that it worked. */
#define DEFAULT_LED_MODE                2
#define DEFAULT_LED_BRIGHTNESS          16  // 1-255; the LED is bright, 16 is plenty

/* --- Charger configuration ----------------------------------------------- */
/* The 10 mA reset default must be overwritten, and the charger watchdog reverts
 * every register after 160 s without an I2C transaction - so this is rewritten
 * on every wake rather than once at first boot (product design §3.3). */
#define BQ25186_REG_ICHG_CTRL       0x04
#define BQ25186_ICHG_500MA          0x4D    // raw register code, bring-up pokes only

/* The cell is the knob; the current follows from it. 0.5C is safe for this
 * 500 mAh pack without leaning on its datasheet allowing 1C, and it stays safe
 * if a larger cell is fitted instead (product design §3.4, which supersedes the
 * 500 mA figure in hardware README §4.2). */
#define BATTERY_CAPACITY_MAH        500
#define BATTERY_CHARGE_RATE_PERCENT 50
#define BATTERY_CHARGE_CURRENT_MA   (BATTERY_CAPACITY_MAH * BATTERY_CHARGE_RATE_PERCENT / 100)

/* Until someone has entered the cell's capacity in setup, nobody has said what
 * is fitted - so the capacity above is a guess, and charging at 0.5C of a guess
 * is not safe. 100 mA is 0.5C of a 200 mAh cell, about the smallest pouch cell
 * anyone would put in this enclosure; a larger cell just charges slower until
 * setup. The charger's own reset default (10 mA) is lower still, so nothing
 * before the firmware's first write is ever above this either. */
#define CHARGE_CURRENT_UNCONFIRMED_MA 100

/* --- Battery measurement -------------------------------------------------- */
/* 1:2 divider, 2 x 100 kOhm with 100 nF to GND. Kept as a number rather than a
 * literal *2 in the code: resistor tolerance means the real ratio is not
 * exactly 2, so calibrating against a multimeter changes this one constant.
 * At 4.2 V the ADC sees 2.1 V, which fits ADC_ATTEN_DB_12. */
#define BATTERY_DIVIDER_RATIO       2.0f
/* With BAT_MEAS_EN low the BSS138 opens the divider's low leg, so the ADC node
 * is pulled up to VBAT through the top 100k and sits there. Every reading
 * therefore starts by discharging the 100 nF through 100k||100k: tau = 5 ms,
 * and it takes about 5 tau to land within a millivolt of VBAT/2.
 * Must also stay above one FreeRTOS tick (10 ms at CONFIG_FREERTOS_HZ=100) -
 * pdMS_TO_TICKS truncates, and anything below a tick does not delay at all. */
#define BATTERY_SETTLE_MS           30
#define BATTERY_ADC_SAMPLES         16      // averaged per reading

/* Endpoints for the linear display/MQTT estimate, not protection thresholds. */
#define BATTERY_PERCENT_EMPTY_MV    3200
#define BATTERY_PERCENT_FULL_MV     4200

/* --- Battery thresholds -------------------------------------------------- */
/* Soft threshold, enforced in firmware: below this the board enters ship mode.
 * The charger's own BUVLO sits at 3.0 V and is only a backstop. */
#define BATTERY_SHIP_MODE_MV        3300
/* Leaving the low state happens higher than entering it. A cell at 3.35 V sags
 * below 3.3 V the moment WiFi transmits, and a single threshold would produce a
 * device that shuts down, gets plugged in, boots and shuts down again
 * (product design §3.2). */
#define BATTERY_RECOVER_MV          3500

/* --- Timing -------------------------------------------------------------- */
/* The soil probe's settle time lives with the other soil constants above.
 *
 * Two separate numbers on purpose: the board wakes to measure, and only every
 * n-th measurement pays for the radio. 5 min x 6 = one publish every half hour
 * is the design target (product design §2).
 *
 * The publish divisor is the design value: the samples in between are kept in
 * RTC memory and sent as one bundle, so nothing is lost by talking to the
 * broker less often. Only the interval is turned down for bench work, where
 * five minutes between log lines just means waiting - at 60 s a bundle of six
 * arrives every six minutes instead of every half hour. */
#define MEASUREMENT_INTERVAL_S      30      // design: 5 * 60
#define PUBLISH_EVERY_N_MEASUREMENTS 1
