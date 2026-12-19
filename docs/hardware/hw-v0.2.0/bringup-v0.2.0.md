# Bring-up log — board rev 0.2.0

First power-up and hardware checks of the rev 0.2.0 board. This file records
what was measured and what it showed; the conclusions that hold go into
[hardware-info.md](../hardware-info.md) once the board is fully checked. The
bring-up tasks that produced these numbers live in `main/bringup/` and are
deleted once their question is answered — this log is what survives them.

What changed from rev 0.1.0 is in
[FIRMWARE_CHANGES_v0.1.0_to_v0.2.0.md](FIRMWARE_CHANGES_v0.1.0_to_v0.2.0.md).

## Setup

| | |
|---|---|
| Board | rev 0.2.0, first assembled unit |
| Power | USB only — **no battery**, no e-ink panel connected |
| Firmware | bring-up build (`RUN_BRINGUP 1`), ESP-IDF v6.0.1, uncommitted on top of `c25f2ab` |
| Chip | ESP32-C6 rev v0.2, 4 MB flash |

## Summary

| # | Question | Result | Date |
|---|---|---|---|
| 1 | Boots, logs over USB-Serial-JTAG | ✅ pass | 2026-12-03 |
| 2 | I²C bus healthy, all three devices answer | ✅ pass | 2026-12-03 |
| 3 | BQ25186 registers sane, charging enabled without firmware (/CE pull-down) | ✅ pass (from STAT0) | 2026-12-03 |
| 4 | Charger `/INT` reaches GPIO2, K3 press visible in the flags | ✅ pass — every press pulses `/INT`, first as TS fault | 2026-12-07 |
| 5 | RGB LED on GPIO15 with supply switch on GPIO8, K2 on GPIO9 | ✅ reported working | 2026-12-03 |
| 6 | Soil electrode responds, usable drive frequency | ✅ works in air/hand, **500 kHz** tentative | 2026-12-06 |
| 7 | Soil electrode in dry and wet soil | ⏳ open | — |
| 8 | TMP112 / AHT20 readings | ✅ both read plausibly, drivers + TMP112 one-shot verified; finger/breath checks and self-heating curve open | 2026-12-10 |
| 9 | Battery measurement | ⏳ open, needs a cell — check polarity first, the connector pins are swapped vs 0.1.0 | — |
| 10 | E-ink (four-colour panel) with BUSY on GPIO17 | ✅ reported working | 2026-12-06 |
| 11 | Deep-sleep current, wake from K3 via `/INT` | ✅ K3 wakes the chip after rework: 100 nF from `/INT` to GND stretches the 128 µs pulse; wake cause reads empty, not EXT1 (§4); sleep current ⏳ open | 2026-12-10 |
| 12 | WiFi: antenna on the new board outline transmits and receives | ✅ pass | 2026-12-06 |

---

## 1–2. Boot and I²C

Boots cleanly, console on USB-Serial-JTAG.

```
i2c_scan: idle levels: SDA(GPIO18)=1 SCL(GPIO19)=1
i2c_scan: SDA(GPIO18): rise time 4 us
i2c_scan: SCL(GPIO19): rise time 1 us
i2c_scan: lines idle high and independent
i2c_scan: SDA=18 SCL=19 as configured: device at 0x38
i2c_scan: SDA=18 SCL=19 as configured: device at 0x48
i2c_scan: SDA=18 SCL=19 as configured: device at 0x6A
i2c_scan: SDA=19 SCL=18 swapped: nothing responded
```

0x38 AHT20, 0x48 TMP112 (spike tip), 0x6A BQ25186 — exactly the expected set.

## 3. BQ25186 register dump (USB, no cell)

| Reg | rev 0.2.0 | rev 0.1.0 baseline | |
|---|---|---|---|
| 0x00 STAT0 | **0x41** | 0x61 | differs, see below |
| 0x01 STAT1 | **0x00** | 0x40 | differs, see below |
| 0x02 FLAG0 | 0x00 | 0x00 | |
| 0x03 VBAT_CTRL | 0x46 | 0x46 | 4.2 V |
| 0x04 ICHG_CTRL | 0x05 | 0x05 | 10 mA reset default |
| 0x05 CHARGECTRL0 | 0x20 | 0x20 | |
| 0x06 CHARGECTRL1 | 0xD6 | 0xD6 | |
| 0x07 IC_CTRL | 0x84 | 0x84 | |
| 0x08 TMR_ILIM | 0x4D | 0x4D | |
| 0x09 SHIP_RST | 0x11 | 0x11 | |
| 0x0A SYS_REG | 0x40 | 0x40 | |
| 0x0B TS_CONTROL | 0x00 | 0x00 | |
| 0x0C MASK_ID | 0x41 | 0x41 | device ID 1 = BQ25186 |

The two differences are the intended rev 0.2.0 change, not a fault:

- **STAT0 0x41**: `CHG_STAT = 2b10` (constant voltage), `VIN_PGOOD = 1`. On
  rev 0.1.0 it was `2b11` (done *or disabled*) because the 10k pull-up held
  `/CE` high. Rev 0.2.0's pull-down R23 leaves charging enabled with no
  firmware involved; with no cell the charger simply regulates BAT at 4.2 V.
- **STAT1 0x00**: `BUVLO_STAT` is gone for the same reason — BAT is held at
  the regulation voltage, so it no longer looks undervoltage.

Pin levels as read by the MCU (charger test, USB, no cell): `/CE=0` (pull-down
R23, nothing drives it), `PG=0` (VIN good), `INT=1` idle.

## 4. Charger `/INT` and K3

Charger test, edge interrupt on GPIO2 counting pulses, USB, no cell:

```
/INT pulse: STAT0=0x01 STAT1=0x08 FLAG0=0x80 | not charging ...      pulses so far 8
/INT pulse: STAT0=0x01 STAT1=0x0A FLAG0=0x00 | ... K3 WAKE1 ...      pulses so far 9
/INT pulse: STAT0=0x01 STAT1=0x09 FLAG0=0x00 | ... K3 WAKE2 ...      pulses so far 10
/INT pulse: STAT0=0x21 STAT1=0x00 FLAG0=0x80 | constant current ...  pulses so far 11
```

- `/INT` reaches GPIO2 and the edge interrupt sees every pulse.
- **A K3 press is a TS event first.** K3 pulls TS/MR to ground, so the moment
  it goes down the charger latches `TS_FAULT` (FLAG0 bit 7), reports
  `TS_STAT = 0b01` (STAT1 0x08, charging suspended) and pulses `/INT`.
  Release pulses again (TS back to normal, charging resumes). Short taps give
  only this pair, about 250 ms apart.
- Held long enough, `WAKE1` follows ~280 ms after the press and `WAKE2`
  ~1.9 s after that, each with its own pulse.
- Consequence for the application: a wake on the first pulse reads the flags
  before WAKE1 exists. `TS_FAULT` / `TS_STAT = 0b01` have to count as a press.
- Side effect: charging pauses for as long as K3 is held.

**Wake from deep sleep** (application build, ext1 `ANY_LOW` on GPIO2, USB
connected, no cell): **does not work on the board as built.** A press during
the 60 s sleep wakes nothing; the board wakes on the timer, and only then does
the application find the press latched in the charger (WAKE1, TS_FAULT) and the
LED go green.

The C6 does notice the pulse: after such a press the timer wake reports
`EXT1` next to `TIMER` in `esp_sleep_get_wakeup_causes()`. The LP IO latches
the 128 µs pulse as a cause, but it does not trigger the wake - the pulse is
too short, as the change notes feared. (An earlier reading of this log took the
EXT1 bit for a successful wake; the user's observation of the timing showed it
was not.)

**Rework 2026-12-10: 100 nF from `/INT` to GND.** Idea: the charger's
open-drain output empties the capacitor within the 128 µs pulse, the 10 k
pull-up (R10) needs τ = 1 ms to refill it, so GPIO2 stays low for ~1-1.5 ms -
long enough for ext1.

Result, verified 2026-12-10: **a K3 press now wakes the board immediately.**
`esp_reset_reason()` says deep sleep, so it is a real wake, not a reset. The
cause bitmap is empty, though: `esp_sleep_get_wakeup_causes()` returns `0x1`
(`ESP_SLEEP_WAKEUP_UNDEFINED`, IDF's "no known bit set"), not EXT1 -
presumably the pulse is over before the PMU latches it. The application
therefore treats every deep-sleep wake that is not the timer as `/INT`; those
are the only two sources it arms. At wake time STAT1 already showed WAKE1 next
to the TS fault in FLAG0.

For rev 0.3.0: place the 100 nF on `/INT` in the schematic (not on TS/MR).

**Sleep test:** Set `RUN_BRINGUP` in `main/main.c` and `RUN_SLEEP_TEST` in
`main/bringup/bringup.c` to 1. The sleep test runs alone, overriding the other
bring-up task switches. Each cycle the device stays awake for 10 s, then enters
deep sleep for up to 10 s. It wakes on the 10 s timer or on a charger `/INT`
pulse (K3 or any other charger event). Light sleep is not tested.

`CHARGER_INT_USE_LP_CORE` in `main/config.h` selects how `/INT` wakes the
chip, in both the application and the sleep test:

| Value | Wake source | Needs the 100 nF rework |
| ----- | ----------- | ----------------------- |
| 1 (default) | LP core watches GPIO2 for a falling edge and wakes the main CPU | No - reported working on the unmodified board |
| 0 | EXT1 `ANY_LOW` on GPIO2 | Yes, see above |

The LP-core variant reserves 4096 bytes of LP RAM (`sdkconfig.defaults`) and
embeds the small LP program in `main/ulp/sleep_wakeup.c`.

LED: green while awake after a timer wake or fresh boot, red for 1 s (then
green) after an `/INT` wake, white when the test has been stopped, off during
sleep. K2 cannot wake deep sleep. An awake heartbeat logs the input levels
about once per second.

To flash without the device sleeping, wake it with K3 or wait for the timer,
then press K2 during the 10 s awake pause. The test stops and the device stays
awake with the LED white until reset. If the USB port is gone, hold K2 and
press RESET, then pick the new COM port.

Deep sleep restarts the ESP32 and disconnects the USB monitor, so reconnect it
after each wake. The log shows the reset reason, raw wake-cause bitmap, timer,
LP-core and EXT1 status, and the input levels. A deep-sleep wake without a
timer bit is reported as `/INT`, because an EXT1 wake can carry no cause bit.
The input levels are snapshots, so a short pulse may already have ended.

## 5. RGB LED and K2

Colour cycle red → green → blue → off on GPIO15, supply switched by Q3 on
GPIO8 (active low), K2 on GPIO9 toggling the supply. Reported working by
visual check; no log excerpt kept. Byte order GRB as expected for SK6812.

## 6. Soil electrode

Circuit: PWM on GPIO14 → R4 10k → electrode (In1.Cu, in the spike) → BAT46 →
1 nF ‖ 1 MΩ → GPIO1 (ADC1 ch1, 12 dB attenuation, curve-fitting calibration).
Each value is the mean of 32 samples after 30 ms settling.

### Reference levels

| GPIO14 | SOIL_MEAS | Meaning |
|---|---|---|
| held low | 1 mV | nothing but the PWM charges the detector ✅ |
| held high | 3200 mV | ceiling, no attenuation |
| PWM, high frequency | → ~1.6 V | floor: the RC removes the AC part, the square wave's mean (½ · 3.3 V) remains |

The usable range is therefore **~1.6 V (fully attenuated) to ~3.2 V**, not 0–3.2 V.

### Sweep, first run (2026-12-06), air vs. hand, mV

| | 100k | 200k | 500k | 1M | 2M | 4M | 8M |
|---|---|---|---|---|---|---|---|
| air | 3081 | 3035 | 2788 | 2330 | 1919 | 1712 | 1626 |
| hand | 3016 | 2842 | 2288 | 1922 | 1724 | 1634 | 1597 |
| Δ | −65 | −193 | **−500** | −408 | −195 | −78 | −29 |

### Sweep, second run (2026-12-06), finer steps, mV

Air: mean of 10 rounds. Hand: the three steady rounds (the first hand round
was taken before the grip, the last while it loosened).

| | 200k | 300k | 400k | 500k | 700k | 1M | 2M |
|---|---|---|---|---|---|---|---|
| air | 3039 | 2964 | 2888 | 2786 | 2588 | 2330 | 1919 |
| hand | 2890 | 2688 | 2511 | 2356 | 2145 | 1960 | 1739 |
| Δ | −149 | −276 | −377 | **−430** | **−443** | −370 | −180 |

### Findings

- **Corner frequency in air ≈ 1 MHz** (half-way point between floor and
  ceiling), i.e. roughly 15 pF electrode + diode + traces with R4 = 10k —
  the low end of the 10–100 pF the design assumed.
- **Noise**: air readings at 500 kHz stay within 2784–2787 mV over 10 rounds
  (±2 mV). The hand signal (~430–500 mV) is about 200× that.
- **Most sensitive: 500–700 kHz**, equal within the grip variation.
  **500 kHz chosen (tentative)**: same sensitivity as 700 kHz but ~200 mV
  more headroom above the 1.6 V floor (~1.2 V vs. ~1.0 V), which wet soil
  will need.
- **Grip matters**: the hand reading at 500 kHz ranged from 2288 to 2453 mV
  between grips — more contact, more capacitance. In soil the equivalent is
  how firmly the soil packs around the spike.
- Ripple within one round (the `±` column of the raw log) is 20–35 mV at
  100–500 kHz; averaging removes it.

### Open

- Dry vs. wet soil at working depth: does wet soil hit the 1.6 V floor at
  500 kHz? If it does, a lower frequency (200–300 kHz) gives more range at the
  wet end.
- Settle time: 30 ms is generous (detector τ = 1 ms); the real driver can
  probably use much less — measure before shortening.
- Dry/wet calibration points for the soil driver come from the same run.

## 8. TMP112 (spike tip) and AHT20 (air)

Both tested together, USB power, board running continuously (no sleep).

```
tmp112_test: config 0x60A0 - TMP112 reset value, 12-bit, 4 Hz continuous
aht20_test: status 0x18: calibrated, idle
aht20_test: air 30.74 degC, 27.32 %RH  (CRC ok, 0 failures so far)
tmp112_test: continuous: tip 26.62 degC
aht20_test: air 30.75 degC, 27.44 %RH  (CRC ok, 0 failures so far)
tmp112_test: continuous: tip 26.62 degC
aht20_test: air 30.68 degC, 27.49 %RH  (CRC ok, 0 failures so far)
```

- **TMP112**: configuration register reads the documented reset value 0x60A0,
  so the part is present and the four traces through the spike work.
  Readings stable to the LSB.
- **AHT20**: calibration bit set at power-up, CRC correct on every reading.
- **AHT20 reads ~4 °C above the tip and well above room temperature.** Most
  likely self-heating of the board, not a sensor fault: in the bring-up build
  the ESP32 never sleeps and the LDO dissipates continuously, and the AHT20
  sits ~8 mm from the charger. The first reading 0.3 s after boot was already
  30.7 °C, i.e. the board was still warm from the previous run. 27 %RH at
  30.7 °C corresponds to roughly 40–45 %RH at 22 °C, a normal room value.
  Consequence for the application: read the AHT20 first after wake, before
  WiFi and the display warm the board.

**Round 2, 2026-12-10: the `components/aht20` and `components/tmp112`
drivers** behind the same bring-up tasks. USB power, board running
continuously.

```
aht20_test: air 28.90 degC, 34.81 %RH  (read took 83 ms | ok 1, CRC bad 0, other errors 0)
tmp112_test: tip 26.31 degC  (read took 41 ms | ok 2, failed 0)
aht20_test: air 28.92 degC, 34.32 %RH  (read took 90 ms | ok 3, CRC bad 0, other errors 0)
tmp112_test: tip 26.31 degC  (read took 41 ms | ok 6, failed 0)
aht20_test: air 28.95 degC, 33.56 %RH  (read took 90 ms | ok 7, CRC bad 0, other errors 0)
```

- Both drivers work. No errors, no CRC failures. Read times are as designed:
  AHT20 90 ms (80 ms conversion), TMP112 41 ms in shutdown + one-shot, the
  application's mode. TMP112 one-shot is therefore also confirmed.
- Same picture as round 1. The AHT20 reads ~2.6 °C above the tip. RH falls
  steadily while the temperature creeps up, which is what self-heating looks
  like: the air at the sensor warms, so the relative humidity drops.
- Against a reference (IKEA meter next to the board, after ~4 min running):
  room 25.5 °C / 42 %RH. AHT20 29.25 °C / 32.1 %RH, TMP112 26.2 °C. The
  room's water vapour (42 % of 3.26 kPa = 1.37 kPa) heated to 29.25 °C
  (saturation 4.07 kPa) gives 33.6 %RH, 1.5 points from what the AHT20 reads.
  That is within the two instruments' tolerance. **The humidity is right for
  the air the sensor actually sits in; that air is ~3.7 °C warmer than the
  room.** It is self-heating of the board, not a code or sensor error. The tip
  sits 0.7 °C above the room: TMP112 tolerance plus a little heat conducted
  down the spike.

Open:
- Self-heating curve: cool down unpowered ≥ 5 min, then log the first
  minutes; ideally next to a room thermometer. Better still, in the
  application build, where the board sleeps and the AHT20 is read right after
  wake.
- Proof of location: tip between two fingers → TMP112 rises, AHT20 does not;
  breathing on the AHT20 → RH jumps.

## 10. E-ink

Four-colour WeAct 1.54" panel (JD79660) on CON1, BUSY on GPIO17. All five
test patterns reported as expected (white, black, quadrant + frame,
checkerboard, four colour bands), image kept after power-off.

## 12. WiFi scan

Active scan with `wifi_test_task` (USB power, board on the desk): nearby
networks were found and listed, so transmit and receive both work through the
chip antenna on the rev 0.2.0 outline. No RSSI comparison against a phone or a
rev 0.1.0 board was made.
