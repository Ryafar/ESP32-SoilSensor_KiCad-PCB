# Soil Sensor – Firmware migration guide: HW Rev 0.1.0 → Rev 0.2.0

> Purpose: tell a firmware developer (human or AI) what changed in the hardware between
> PCB Rev 0.1.0 and Rev 0.2.0, so that the existing v0.1.0 firmware can be adapted.
> Source: KiCad netlists of Git tag `v0.1.0` vs. commit `94ed84c` (schematic and PCB checked, they match).
> Generated 2026-12-03.

## 0. TL;DR

- **Same MCU**: ESP32-C6FH4 (QFN32, 4 MB internal flash, 40 MHz crystal). USB is still on the native USB-Serial-JTAG (GPIO12/13).
- **8 GPIOs changed function**: GPIO2, GPIO8, GPIO14, GPIO15, GPIO17, GPIO20 (+ GPIO9 now has a new role in firmware). See the table in section 1.
- **Moved signals**: BQ25186 `/INT` GPIO20 → **GPIO2**; e-paper `BUSY` GPIO2 → **GPIO17**; RGB LED data GPIO8 → **GPIO15**.
- **Removed**: red status LED on GPIO17, external soil sensor connector CON2 (+ its power switch on GPIO14).
- **New**: on-board capacitive soil moisture measurement (PWM on GPIO14, ADC on GPIO1), TMP112 soil temperature (I²C 0x48), AHT20 air temperature/humidity (I²C 0x38), RGB LED power switch (GPIO8, active LOW), two side buttons.
- **Behaviour change**: `CHARGE_EN` (/CE of BQ25186) now has a **pull-down** → charging is enabled by default (was pull-up = disabled by default).

---

## 1. GPIO map – old vs. new

ESP32-C6 pin numbers refer to the QFN32 package.

| GPIO | Pin | Rev 0.1.0 | Rev 0.2.0 | Changed? |
|---|---|---|---|---|
| GPIO0 (ADC1_CH0, LP) | 6 | `BAT_MEAS` – battery voltage (ADC) | `BAT_MEAS` – unchanged | no |
| GPIO1 (ADC1_CH1, LP) | 7 | `SOIL_MEAS` – analog output of the external soil sensor on CON2 | `SOIL_MEAS` – DC output of the on-board peak detector (see 3.1) | **meaning changed** |
| GPIO2 (LP) | 8 | e-paper `BUSY` (input) | BQ25186 `/INT` (input, active LOW, 10k pull-up R10) – deep-sleep wake source | **yes** |
| GPIO3 | 9 | e-paper `RST` | e-paper `RST` (net renamed `EINK_RST`) | no |
| GPIO4 | 10 | e-paper `D/C` | e-paper `D/C` (`EINK_D/C`) | no |
| GPIO5 | 11 | e-paper `CS` | e-paper `CS` (`EINK_CS`) | no |
| GPIO6 | 12 | e-paper `CLK` | e-paper `CLK` (`EINK_CLK`) | no |
| GPIO7 | 13 | e-paper `SDO` (MOSI) | e-paper `SDO` (`EINK_SDO`) | no |
| GPIO8 (strapping) | 14 | addressable RGB LED data (old LED U2, 10k pull-up R1) | `RGB_EN` – power switch of the RGB LED, **active LOW** (P-FET Q3, 100k pull-up R7) | **yes** |
| GPIO9 (strapping, BOOT) | 15 | BOOT button SW2 (active LOW, R3 10k pull-up, C5 100 nF) | BOOT/user button K2, net `USER_BUTTON` – same circuit, now used as **"next" button** in firmware | role only |
| GPIO12 / GPIO13 | 16 / 17 | USB D− / D+ | unchanged | no |
| GPIO14 | 18 | `SOIL_POWER` – supply switch for the external soil sensor, active LOW (P-FET Q3) | `PWM` – square-wave drive for the soil electrode (via R4 10k) | **yes** |
| GPIO15 (strapping) | 19 | unused, test pad H3 | `RGB_DATA` – data line of the SK6812MINI-HS RGB LED | **yes** |
| GPIO16 (U0TXD) | 21 | `BAT_MEAS_EN` (active HIGH, N-FET Q4) | unchanged | no |
| GPIO17 (U0RXD) | 22 | `LED1` – red status LED, active HIGH | e-paper `BUSY` (`EINK_BUSY`, input) | **yes** |
| GPIO18 | 23 | I²C `SDA` | unchanged (more devices on the bus) | no |
| GPIO19 | 24 | I²C `SCL` | unchanged | no |
| GPIO20 | 25 | BQ25186 `/INT` | **unused** – only routed to solder pad H4 (spare/debug) | **yes** |
| GPIO21 | 26 | `CHARGE_EN` (BQ25186 /CE, 10k **pull-up**) | `CHARGE_EN` (10k **pull-down** R23) | **default changed** |
| GPIO22 | 27 | `POWER_GOOD` (BQ25186 /PG, active LOW, R14 pull-up) | unchanged | no |
| GPIO23 | 28 | `PAPER_POWER` – e-paper supply, active LOW (P-FET Q2, R6 pull-up) | unchanged (net renamed `EINK_POWER_EN`) | no |
| CHIP_PU | 4 | reset RC: R2 10k / C4 1 nF | R2 10k / C4 **1 µF** (longer, more reliable power-on reset) | no FW impact |

Suggested pin definitions for Rev 0.2.0:

```c
// ---- Rev 0.2.0 pin map (ESP32-C6) ----
#define PIN_BAT_MEAS        GPIO_NUM_0   // ADC1_CH0, divider 100k/100k -> Vbat = 2 * Vadc
#define PIN_SOIL_MEAS       GPIO_NUM_1   // ADC1_CH1, peak detector output
#define PIN_CHG_INT         GPIO_NUM_2   // BQ25186 /INT, active LOW, LP GPIO (deep-sleep wake)
#define PIN_EINK_RST        GPIO_NUM_3
#define PIN_EINK_DC         GPIO_NUM_4
#define PIN_EINK_CS         GPIO_NUM_5
#define PIN_EINK_CLK        GPIO_NUM_6
#define PIN_EINK_MOSI       GPIO_NUM_7
#define PIN_RGB_EN          GPIO_NUM_8   // active LOW (P-FET), pulled up -> LED off by default
#define PIN_USER_BUTTON     GPIO_NUM_9   // active LOW, HW debounced (10k/100nF), BOOT strap
#define PIN_SOIL_PWM        GPIO_NUM_14  // square wave to the soil electrode
#define PIN_RGB_DATA        GPIO_NUM_15  // SK6812MINI-HS DIN
#define PIN_BAT_MEAS_EN     GPIO_NUM_16  // active HIGH
#define PIN_EINK_BUSY       GPIO_NUM_17
#define PIN_I2C_SDA         GPIO_NUM_18
#define PIN_I2C_SCL         GPIO_NUM_19
#define PIN_SPARE_H4        GPIO_NUM_20  // unused, solder pad
#define PIN_CHARGE_EN       GPIO_NUM_21  // BQ25186 /CE: LOW = charge enabled (pull-down on board)
#define PIN_POWER_GOOD      GPIO_NUM_22  // BQ25186 /PG, active LOW
#define PIN_EINK_POWER_EN   GPIO_NUM_23  // active LOW (P-FET)
```

---

## 2. Removed hardware

| Rev 0.1.0 part | Was on | Firmware action |
|---|---|---|
| LED1 (red status LED, 1.8k) | GPIO17, active HIGH | Remove all LED1 code. GPIO17 is now an **input** (e-paper BUSY) – never drive it. Use the RGB LED for status instead. |
| LED2 (VBUS indicator), LED3 (3.3V power LED) | hardwired | none (lower sleep current now) |
| CON2 (3-pin JST PH, external capacitive soil sensor) + Q3 as sensor power switch | GPIO14 (power, active LOW), GPIO1 (analog in) | Remove the old "power sensor → wait → read ADC" routine and its calibration. |
| Old addressable RGB LED U2 (Würth 1312020030000) with pull-up R1 | GPIO8 (data) | RGB LED is now a different part on a different pin (see 3.4). |
| H3 test pad | GPIO15 | GPIO15 is now RGB data. |
| SW2 / SW3 (KMR221 top buttons) | GPIO9 / BQ25186 TS/MR | Replaced by side buttons K2 / K3, same circuits (see 3.5). |

---

## 3. New / changed functions in detail

### 3.1 Soil moisture (capacitive, on-board electrode) – NEW

Circuit:

```
GPIO14 (PWM) ──[R4 10k]──┬──[D4 BAT46 Schottky]──┬────────► GPIO1 (SOIL_MEAS, ADC1_CH1)
                         │                       │
                  electrode in the spike     [C24 1nF] [R5 1M]
                  (capacitance to soil/GND)      │        │
                                                GND      GND
```

Principle: R4 and the electrode capacitance (≈10–100 pF, depends on soil moisture) form an RC low-pass. A high-frequency square wave on GPIO14 is attenuated more when the soil is wetter. D4 + C24 form a peak detector, R5 discharges it (τ = C24·R5 = 1 ms). The ADC reads a DC voltage.

- Wetter soil → higher capacitance → **lower** voltage on SOIL_MEAS.
- Max. voltage ≈ 3.3 V − Vf(D4) ≈ 3.0 V → use **ADC_ATTEN_DB_12** (full range), ADC1 oneshot driver, use calibration (`adc_cali_*`).

Measurement sequence (suggestion):

1. Start LEDC on GPIO14: **~1–2 MHz, 50 % duty**, low duty resolution (e.g. 80 MHz source / 2^5 = 2.5 MHz, or 4–5 bit for 1–2 MHz). Exact frequency to be tuned on the prototype – make it a configurable constant.
2. Wait **≥ 5 ms** (≥ 5 τ of the peak detector) for SOIL_MEAS to settle.
3. Take several ADC samples (e.g. 16–64) and average them.
4. Stop LEDC and drive GPIO14 **LOW** (idle state, so C24 discharges and no current flows). Note: in Rev 0.1.0 the idle state of GPIO14 was HIGH (sensor off) – this is now inverted.
5. Convert to moisture % with a two-point calibration (dry air / water), values stored in NVS. Old calibration values from Rev 0.1.0 are **not valid**.

Notes: the diode has temperature-dependent leakage (Schottky + 1 MΩ) → consider temperature compensation with the soil temperature (3.2) later. Keep the PWM on only during the measurement (power).

### 3.2 Soil temperature – TMP112AIDRLR (U2) – NEW

- I²C address **0x48** (ADD0 = GND), on the shared bus (SDA GPIO18, SCL GPIO19).
- Pin- and register-compatible with TMP102: temperature register 0x00, 12-bit, 0.0625 °C/LSB (left-justified in 16 bit → `raw >> 4`), config register 0x01.
- Low power: put it in shutdown mode (SD bit) and use one-shot conversions (OS bit) before each reading. Default after power-up is continuous conversion.
- ALERT pin is **not connected** → don't use it.
- Located at the spike tip (in the soil).

### 3.3 Air temperature / humidity – AHT20 (U9) – NEW

- I²C address **0x38**, shared bus.
- Standard AHT20 sequence: wait ≥ 40 ms after power-up, read status (0x71) and check the calibration bit (if not set: send 0xBE 0x08 0x00), trigger measurement 0xAC 0x33 0x00, wait ≥ 80 ms, read 7 bytes (status + 5 data + CRC).
- The sensor sits ~8 mm from the charger IC: **readings are invalid / too warm while charging** (`POWER_GOOD` LOW / charging active) → flag or skip readings in that state.

I²C bus summary (Rev 0.2.0): BQ25186 **0x6A**, TMP112 **0x48**, AHT20 **0x38**. No conflicts.

### 3.4 RGB LED – SK6812MINI-HS (U8) – CHANGED

| | Rev 0.1.0 | Rev 0.2.0 |
|---|---|---|
| Part | Würth 1312020030000 (always powered) | SK6812MINI-HS |
| Data | GPIO8 (with 10k pull-up) | **GPIO15** (no pull-up) |
| Power | always on 3.3 V | switched by P-FET Q3, **GPIO8 = LOW → LED powered** |

- Protocol: WS2812-compatible, 800 kHz, **GRB** order (SK6812). Use the ESP-IDF `led_strip` component with the RMT backend, 1 LED.
- Sequence: GPIO8 LOW → wait ~1 ms → send color → … → when done: drive GPIO15 LOW, then GPIO8 HIGH (or input; R7 pulls it HIGH).
- Keep **GPIO15 LOW whenever the LED is unpowered**, otherwise the LED can be back-powered through DIN.
- GPIO8 is a strapping pin; R7 pulls it HIGH at reset, which is the required level and also keeps the LED off. In deep sleep the pin floats → R7 keeps the LED off. Do not enable `gpio_hold` with GPIO8 LOW before sleep.
- GPIO15 is also a strapping pin (JTAG source select) but is ignored with default eFuses → OK to use for data.

### 3.5 Buttons – CHANGED

| Button | Rev 0.1.0 | Rev 0.2.0 | Firmware |
|---|---|---|---|
| Reset | SW1 (top) | SW1 (top), unchanged | – |
| GPIO9 | SW2 BOOT only | **K2** side button, net `USER_BUTTON` | **"next" / user input**. Active LOW, hardware debounced (10k/100 nF ≈ 1 ms), add software debounce anyway. Holding it during reset still enters download mode. GPIO9 is **not** an LP GPIO → it can wake from light sleep (`gpio_wakeup_enable`) but **not from deep sleep**. |
| BQ25186 TS/MR | SW3 | **K3** side button | **"select" / power**. Not connected to a GPIO! The BQ25186 detects the press and reports it via `/INT` (GPIO2) and its flag registers: ≥ 300 ms short press = wake/show, ≥ 2 s = "select", ≥ 10 s = hardware reset or ship mode (configurable via `PB_LPRESS_ACTION`). |

### 3.6 BQ25186 /INT → GPIO2 – CHANGED (was GPIO20)

- Active LOW, open drain, 10k pull-up R10. **Only a ~128 µs pulse.**
- GPIO2 is an LP GPIO → deep-sleep wake via ext1:
  `esp_sleep_enable_ext1_wakeup_io(1ULL << GPIO_NUM_2, ESP_EXT1_WAKEUP_ANY_LOW);`
- `/INT` fires both for button (MR) events and charger events (unless masked in the BQ25186 mask registers). After wake/interrupt, **read the BQ25186 flag registers over I²C** to distinguish "button short press", "button long press" and charger events (flags clear on read). Check register addresses/bits in the BQ25186 datasheet.
- At runtime use a GPIO interrupt on the falling edge of GPIO2.
- To be verified on the prototype: whether the 128 µs pulse reliably wakes the chip from deep sleep. Fallback: periodic timer wake + poll the flag registers.
- GPIO20 is now free (H4 solder pad).

### 3.7 E-paper BUSY → GPIO17 – CHANGED (was GPIO2)

- All other e-paper pins (CON1) are unchanged; only BUSY moved.
- GPIO17 is the default **U0RXD** pin. Make sure the console runs on **USB-Serial-JTAG** (`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`) or at least that nothing configures UART0 RX on GPIO17. Configure GPIO17 as a plain input.
- BUSY is no longer on an LP GPIO → it can't be used as a deep-sleep wake source (it wasn't needed anyway).

### 3.8 CHARGE_EN default – CHANGED

- Rev 0.1.0: R13 pull-**up** → /CE HIGH → charging **disabled** unless firmware drives GPIO21 LOW (also in deep sleep!).
- Rev 0.2.0: R23 pull-**down** → /CE LOW → charging **enabled** by default, also during deep sleep and while the firmware is not running.
- Firmware: leave GPIO21 as input (or drive LOW) for normal charging; drive HIGH only to actively disable charging (e.g. over-temperature). Remove any code that holds GPIO21 LOW during deep sleep.

---

## 4. Unchanged (for reference)

- Battery measurement: GPIO16 HIGH enables the divider (Q4 BSS138), read GPIO0 (ADC1_CH0), divider 100k/100k → Vbat = 2 × Vadc. Settle time after enable needed (100k source impedance, C22 at the ADC).
- Note (unchanged since v0.1.0): GPIO16 is U0TXD – the ROM bootloader prints on it during boot, so BAT_MEAS_EN toggles briefly at boot. Harmless.
- `POWER_GOOD` GPIO22 (active LOW), e-paper power GPIO23 (active LOW), I²C pins, USB.
- Battery connector polarity was corrected in hardware – no firmware impact.

---

## 5. Migration checklist

1. Replace the pin definitions with the Rev 0.2.0 map (section 1). Ideally make the board revision a build option (`BOARD_REV_0_1_0` / `BOARD_REV_0_2_0`) if old boards are still used.
2. Move BQ25186 `/INT` handling from GPIO20 to GPIO2; set up ext1 deep-sleep wake on GPIO2 (LOW).
3. Move e-paper BUSY from GPIO2 to GPIO17; ensure console = USB-Serial-JTAG.
4. Remove the red LED (GPIO17) code; route status indications to the RGB LED.
5. RGB LED: data on GPIO15 (RMT/`led_strip`, GRB), power enable GPIO8 active LOW, keep data LOW when off.
6. Replace the old soil sensor routine (GPIO14 power switch) with the PWM + peak-detector routine (section 3.1); new calibration.
7. Add drivers: TMP112 (0x48, one-shot mode) and AHT20 (0x38); skip/flag AHT20 readings while charging.
8. Buttons: GPIO9 = "next" (light-sleep wake only); K3 events via BQ25186 flags after `/INT`.
9. CHARGE_EN: charging now enabled by default; remove LOW-hold logic for deep sleep.
10. Before deep sleep: PWM (GPIO14) LOW, RGB data (GPIO15) LOW and GPIO8 released, e-paper powered off (GPIO23 HIGH), BAT_MEAS_EN (GPIO16) LOW, TMP112 in shutdown.
