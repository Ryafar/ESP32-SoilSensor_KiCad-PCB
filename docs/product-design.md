# Product Design

What the device *does*: states, intervals, thresholds, what it stores and what
it reports.

Third of three documents, and the authority on behaviour:

| Document | Authority on | Answers |
|---|---|---|
| [hardware/hardware-info.md](hardware/hardware-info.md) | the board | which pin, which part, which voltage |
| [firmware-architecture.md](firmware-architecture.md) | the code | which component owns what, what may include what |
| this file | the device | what happens on a wake, and why |

Where this file and the hardware document disagree about a voltage or a pin, the
hardware document wins. Where it and the architecture document disagree about
behaviour, this one wins and the other gets fixed.

Status: partly implemented. `main/app/` runs the measure-and-report half of §2
- charger configuration, battery reading, the threshold branch, soil sampling,
an MQTT publish with Home Assistant discovery, and the e-paper screen - on a
one-minute timer instead of a deep-sleep cycle, so it can be watched in a
terminal.

The screen is redrawn on a **reporting cycle only, and only when the picture
would actually differ** - two gates, both load-bearing:

* A refresh costs 2.5 s on the black/white panel and about 21 s on the
  four-colour one, with the rail up throughout: order 0.1 mAh a time. At one
  per wake that is roughly 29 mAh a day, more than everything else on the board
  combined. So the panel shares the radio's cadence: every 6th measurement.
* The change test alone would not be enough anyway. One percentage point is
  15 mV on this scale, inside the probe's own noise, so the displayed value
  jitters and every jitter would look like a change. `SOIL_DISPLAY_STEP_PERCENT`
  requires two points of movement - unless a colour threshold is crossed, or the
  reading appears or disappears, which redraw immediately.
* The climate row under the moisture bar (soil temperature, air temperature,
  air humidity, whole numbers; empty cell when the sensor is switched off,
  dashes when it failed; a setting, see §8.4) has the same kind of gate: a temperature has to move
  1 °C and humidity 3 points from what is on the glass. Redrawing whenever the
  rounded number flips would redraw a room sitting at x.5 degrees every cycle.
* The battery icon redraws once the cell has moved 50 mV from the voltage it was
  drawn at - a distance, not fixed 50 mV buckets, so a cell resting on a bucket
  edge cannot redraw an unchanged icon every cycle. A failed reading appearing
  or disappearing, charging starting or stopping, and a different runtime text
  redraw immediately.

The panel rail goes down after every refresh - e-paper holds its image with no
power - and the comparison state lives in RTC memory, so both gates keep working
across sleep cycles. Without that state, every wake would redraw the same
picture.

The low-battery screen is the exception and ignores both gates: it goes up
immediately, because the cycle it appears on is the last one before ship mode.

The measurement counter, buffered samples, last drawn screen, discovery state,
and battery-runtime history survive deep sleep in RTC memory.

Beside the battery icon, the optional runtime estimate shows hours below one
day (for example `20h`) or whole days (`2d`). It extrapolates from the first
reading at least ten minutes after USB disconnection to the lowest reading
since then and the 3.3 V ship-mode threshold. The readings survive deep sleep;
USB charging starts a new history. Once a drop is measured, the estimate is
updated even if voltage rises, using the lowest reading and elapsed time.
Before a measurable drop, while USB is present, or when the value cannot fit,
the screen shows `--`. A reset or
power loss also clears the history. Saving settings restarts the device, so
changing the measurement or publish interval starts a fresh estimate; the
restart after a cancelled or timed-out setup also clears it. This is a rough
voltage-based projection, not hour-accurate knowledge: LiPo voltage, temperature, measurement noise and
changes in load can make it inaccurate; a single low outlier remains in use
until the next charge. The configured battery percentage
remains in MQTT and is still used for the icon.

Not implemented yet, and each one changes what the numbers mean:

* **The sleep current** (§3.5). Deep sleep itself is implemented - the firmware
  measures once per boot and sleeps - but nobody has put a meter in the USB lead
  yet, so the budget below is still arithmetic.
* ~~Ship mode on a flat cell~~ — armed. Below `BATTERY_SHIP_MODE_MV` with no
  USB the firmware writes `SHIP_RST` over I²C, the BATFET opens and the cell is
  disconnected. `APP_ALLOW_SHIP_MODE` in `app_run.c` still turns it back into a
  log line for bench work. **The divider ratio is still the nominal 2.0**, and
  2 % of resistor tolerance is 66 mV on the threshold — worth calibrating
  against a multimeter now that the number decides when the board switches
  itself off.
* **Timestamps and SNTP** (§5). Samples carry a sequence number and an age, not
  a wall-clock time.
* **The charger's latched FLAG0 events.** Nothing reads them, and they clear on
  read - so a fault that came and went between two wakes leaves no trace.
* **Calibration from NVS** (§7). Compile-time constants only, and the wet point
  is a placeholder.

---

## 1. What it is

A soil-moisture sensor that lives in a plant pot on a single LiPo cell, shows
the current reading on e-paper, and reports to Home Assistant over MQTT. It is
asleep almost all of the time.

Three properties drive every decision below:

* **The cell is small.** 500 mAh, and there is no way to recharge it except
  someone noticing and plugging in USB-C. Everything is measured against what it
  costs per day.
* **E-paper holds its image with no power.** The display is only a cost when it
  changes, which makes a slow refresh rate free rather than a compromise.
* **Nothing is urgent.** Soil dries out over days. A reading that is twenty
  minutes old is as useful as one from this second, and that slack is what pays
  for the battery life.

---

## 2. The wake cycle

Deep sleep clears RAM, so there is no long-running program and there are no
persistent tasks. The application is a linear sequence that runs from the top on
every wake, and the only thing that carries across is what was deliberately put
in RTC memory (§4).

`CHARGER_INT_USE_LP_CORE` in `main/config.h` selects the `/INT` wake method.
The default, `1`, uses the LP core to catch the short charger pulse without
rework. Set it to `0` for EXT1 only when a 100 nF capacitor is fitted from
`/INT` to GND; the unstretched pulse does not reliably wake EXT1. Charger
events as well as K3 can wake the board.

```
WAKE (RTC timer)  or  K3 / charger event (/INT on GPIO2)
  or  COLD BOOT (USB inserted, reset, exit from ship mode)
  │
  ├─ rails to a safe state: soil drive stopped, PAPER_POWER off, RGB unpowered
  ├─ I2C up, configure the charger  ─── every wake, not once (see §3.3)
  ├─ read the charger's latched flags (STAT1 WAKE1/WAKE2, FLAG0)
  │     ├─ /INT but no K3 press ──► log, sleep until the measurement already due
  │     └─ K3 pressed ────────────► this cycle publishes and redraws, whatever
  │                                  the every-6th rule says
  ├─ read the optional sensors that are switched on (§6.3): AHT20 air
  │  temperature and humidity, TMP112 soil temperature ─── now, before the
  │  radio and the panel warm the board
  ├─ read VBAT through the divider, read VIN_PGOOD
  │
  ├── VBAT < 3.3 V  and  no USB ───────────► LOW BATTERY  (§3.2)
  │        ├─ try to publish retained MQTT status "battery_empty"
  │        ├─ e-ink: red/black skull, full refresh
  │        ├─ e-ink to sleep, panel rail down
  │        └─ I2C write: ship mode      ◄── the last instruction that executes
  │
  ├── VBAT < 3.5 V  and  USB present ──────► CHARGE WAIT  (§3.2)
  │        └─ same as MEASURE: the board runs from VIN, not from the cell
  │
  └── VBAT ok ─────────────────────────────► MEASURE
           ├─ soil: rail on, settle, average, rail off
           ├─ append {timestamp, soil_mv, soil_pct, vbat_mv, charging, and the
           │  optional readings} to the RTC ring buffer
           ├─ wake_count++
           │
           ├─ every 6th wake ─────────────► PUBLISH
           │        ├─ WiFi up
           │        ├─ SNTP  ─── every cycle, the clock drifts (§5)
           │        ├─ MQTT up; discovery on the first connect after a cold boot
           │        ├─ send the bundle; clear the buffer only on success
           │        ├─ MQTT and WiFi down
           │        └─ e-ink refresh
           │
           └─ deep sleep, 5 min
```

The order is not arbitrary. The battery is read before anything else is powered
because every other branch depends on the answer, and because a measurement
taken on a collapsing rail is worse than no measurement. The display is the last
thing before sleep because it is the only step that can be skipped without
losing data.

WiFi and MQTT run only for a publish attempt and are stopped before the
display refresh, including when deep sleep is disabled for bench work. Setup
mode keeps its network active while the configuration page is in use.

---

## 3. Power

### 3.1 The two thresholds

| Threshold | Where measured | What happens |
|---|---|---|
| **3.3 V** | ESP32 ADC on `BAT_MEAS` | firmware commands ship mode |
| **3.0 V** | BQ25186 internal BUVLO | the charger cuts the cell itself |

The 3.0 V hardware cutoff is a backstop that should never be reached. 3.0 V
under load is already deep discharge for a 1-cell LiPo; acting at 3.3 V leaves
the cell in a state it recovers from.

### 3.2 Hysteresis, and why it is not optional

Leaving the low-battery state happens at **3.5 V**, not 3.3 V. A cell at 3.35 V
sags below 3.3 V the moment WiFi transmits, so a single threshold produces a
device that shuts down, gets plugged in, boots, and shuts down again.

**While USB is present the device never enters ship mode.** Ship mode opens the
BATFET and the only ways back are USB or a long press on SW3 (the charger's
TS/MR button) — so entering it
while charging would strand a device that is already being rescued.

Between 3.3 V and 3.5 V with USB present the device is in CHARGE WAIT, which
measures and publishes like MEASURE: with VIN present the charger's power path
feeds the system from USB, so the soil drive and a WiFi transmission do not
load the low cell. The state exists so the log and the payload say that the
cell is low and charging.

Earlier versions skipped the measurement here. On rev 0.2.0 that left gaps
whenever a board ran on USB without a cell: the charger is enabled by hardware,
cycles its output capacitor between roughly 3.4 and 4.2 V, and the battery
reading lands in this band every few cycles.

### 3.3 The charger is configured on every wake

The BQ25186 watchdog resets all registers to their defaults after 160 s without
an I²C transaction (hardware README §4.3). A device that sleeps for 5 minutes
therefore wakes up to a charger set to 10 mA every single time.

This is not a problem to work around, it is simply how the part behaves: charger
configuration is **stateless**, rewritten on every wake, never assumed.

### 3.4 Charge current

| Setting | Value |
|---|---|
| Cell | 500 mAh, 1-cell LiPo |
| Charge rate | 0.5C |
| Charge current | **250 mA** |
| Charge voltage | 4.2 V (the BQ25186 reset default, left alone) |

0.5C is the conservative choice: it is safe for the 500 mAh cell without
depending on that cell's datasheet allowing 1C, and it stays safe if a 1000 mAh
cell is fitted instead. The capacity is the knob in `main/config.h`; the current
is derived from it, so swapping the cell is one number.

> This supersedes the 500 mA (1C) figure in hardware README §4.2, which was
> chosen before the cell was settled.

### 3.5 Budget

Rough, and to be replaced with measurements:

| Item | Per day |
|---|---|
| Deep sleep (~10 µA target, ESP32-C6 plus charger quiescent) | ~0.24 mAh |
| 288 wakes for a soil + battery measurement | small, dominated by settle time |
| 48 WiFi + MQTT cycles | **the dominant cost** |
| 48 e-ink refreshes | small on the black/white panel |

The publish cycle is what the interval choice is really about. Everything else
is noise next to bringing up a radio.

---

## 4. Where data lives

Three kinds of data with three different lifetimes, and putting them in the
wrong place is how flash gets worn out or calibration gets lost.

| What | Where | Survives | Why |
|---|---|---|---|
| Soil calibration points, divider ratio | **NVS** | everything | written a handful of times ever, must survive ship mode |
| Sample ring buffer, `wake_count`, last displayed state, frames since full refresh | **RTC RAM** | deep sleep | free to write, no flash wear, and losing it on a power cut costs nothing |
| The readings themselves, long term | **MQTT / Home Assistant** | — | the server is the archive; the device is not a logger |

**NVS is not for measurements.** It is a key-value store for configuration.
Writing a sample to it every five minutes uses it against its purpose and spends
flash endurance on data that is about to be transmitted anyway.

The ring buffer is sized at 24 slots — two hours of samples — so a broker that
is down for an hour costs nothing. On overflow the oldest sample is dropped:
recent soil moisture is worth more than old soil moisture, and the number of
dropped samples is published alongside the data so a gap in a graph has an
explanation rather than being a mystery.

Implemented in `main/app/app_buffer.c`. Two rules make it work: a sample is
buffered *before* any attempt to publish, so a failed transmission is not a lost
reading, and the buffer is cleared **only** after the broker has acknowledged
the message. A missing PUBACK, a refused connection or no association at all all
leave the samples in place, and the next cycle sends more rather than less.

---

## 5. Time

There is no external 32.768 kHz crystal — GPIO0 and GPIO1 double as the crystal
pins on the C6 and both are used as ADC inputs here. The RTC therefore runs on
an internal oscillator that drifts.

The RTC clock keeps running through deep sleep, so `time()` is continuous across
wakes. SNTP runs on **every publish cycle**, while WiFi is up anyway, which
bounds the drift to whatever accumulates in 30 minutes. Timestamps on buffered
samples are good to seconds, which is far more than the data needs.

Before the first successful SNTP sync the clock is meaningless. Samples taken in
that window are stamped, sent, and marked as unsynchronised rather than
discarded.

---

## 6. Reporting

### 6.1 MQTT Discovery

The device publishes Home Assistant discovery configuration on its first MQTT
connection after a cold boot, so the entities appear without anything being
configured by hand:

* soil moisture (%), and the probe voltage it is derived from
* battery voltage (V) and estimated battery level (%)
* charging state
* last known device status, as a diagnostic
* signal strength, as a diagnostic
* measurement cycles, successful WiFi sends, and deep-sleep wake-ups, as diagnostics
* cumulative awake and deep-sleep time in seconds, as diagnostics
* soil temperature, air temperature, air humidity, if switched on (§6.3)

The diagnostic entity uses the retained topic `soilsensor/<device-id>/status`,
without an expiry, so its last received value remains visible after shutdown:
`ok`, `charging`, `battery_low`, `battery_empty`, or `battery_unknown`.
`battery_low` means USB is present, the cell is below the recovery threshold,
and the charger is not reporting charging; `battery_unknown` means the battery
reading failed. Before ship mode the device attempts to publish `battery_empty`
with QoS 1, then displays the skull and disconnects the battery even if
publishing fails. After power is restored, the first normal reporting cycle
replaces that retained value. A retained value is the **last known status**, not
proof the device is currently online or that ship mode succeeded. If WiFi,
MQTT, or the battery fails before delivery, Home Assistant cannot receive the
shutdown status; offline mode cannot send it. Survival across a broker restart
also requires broker persistence. On a monochrome display the skull is black
and white.

### 6.2 What a bundle looks like, and the limitation

Home Assistant records an MQTT value with the **time it received it**. Timestamps
inside the payload do not change that. Six samples sent together therefore
appear in the history as six points a few seconds apart, not spread over the
half hour they were taken in.

So the payload does two things at once:

* the **most recent** sample is the entity's state — that is what Home Assistant
  graphs and what its history is built from;
* the **whole bundle** rides along as a JSON attribute, timestamps included.

Nothing is lost, the resolution of the HA graph is 30 minutes, and if true
5-minute history is wanted later the data is already in the payload — it needs a
consumer that can backfill (InfluxDB, or an HA automation writing to the
recorder), which is work on the server, not in firmware.

The state and each bundled sample contain `battery_pct` (or `null` if the
battery reading failed), alongside `vbat_mv`. It is a clamped, linear voltage
estimate using the current setup endpoints, not a fuel gauge; buffered
voltages are mapped using the settings in effect when they are published.

The top-level `measurement_cycles`, `wifi_sends`, and `deep_sleep_wakes` fields
feed diagnostic entities. They count measurement cycles, acknowledged
state-bundle publishes, and all deep-sleep wake-ups respectively. Wake-ups
without a measurement are reported on the next publish. These counters survive
deep sleep and reset after a cold boot or whenever a measurement detects USB
power. Sending the current bundle after a reset increments `wifi_sends`.
The separate sample sequence is not reset when USB power is detected.

The diagnostic fields `awake_s` and `deep_sleep_s` count cumulative time in
seconds using the ESP timer and the RTC clock. They survive deep sleep and reset
on a cold boot or whenever a measurement detects USB power, like the battery
runtime estimate. Charging does not need to be complete. Between measurements
the counters continue running, including while USB is connected. Sleep time
includes early wake-up overhead before the ESP timer starts; awake time in a
state message ends at the publish attempt.
Wake-ups without a publish are included in the next state message.

The alternative — publishing every 5 minutes and skipping the bundle — trades
that away for six times as many WiFi cycles. That was the right first
implementation, because it proved the whole chain with none of the buffering
logic; now that the buffer exists, `PUBLISH_EVERY_N_MEASUREMENTS` is back to the
design value of 6.

Each bundle entry carries `age_s` rather than a timestamp. There is no SNTP yet,
so an absolute time would be seconds since this board last cold-booted, which no
consumer can interpret; an age can be subtracted from the time of receipt and is
correct whether or not a clock was ever synchronised.

### 6.3 Optional sensors

Since rev 0.2.0 the board carries two sensors that are optional:

| Setting | Part | Payload fields | Entities |
|---|---|---|---|
| soil temperature | TMP112 at the spike tip | `soil_temp_c` | Soil temperature |
| air | AHT20 on the board | `air_temp_c`, `air_rh` | Air temperature, Air humidity |

Each is a switch with three outcomes, and they are deliberately different:

* **Off:** not read, the field is absent from the payload, and the entity is
  removed from Home Assistant with an empty retained discovery message. A board
  without the spike, or a user who does not want the entities, gets a device
  that does not pretend to have them.
* **On, reading failed:** the field is `null`, and Home Assistant shows
  "unknown". The cycle carries on regardless: a broken trace in the spike must
  not cost the moisture reading or the deep sleep.
* **On, reading ok:** the value, in °C or %RH with two decimals. Those are the
  sensors' own hundredths, not the precision of the reading.

Both are read right after waking, before WiFi and the panel. The reason was
measured on rev 0.2.0 (bring-up §8): with the board running continuously, the
AHT20 reads ~3.7 °C above the room. Its humidity is correct for that warmer air,
so it is too low for the room. The heat comes from the ESP32, the radio and the
charger, so the only firmware lever is reading early. While charging, the
charger keeps warming the board even through deep sleep, so air readings with
`charging: true` will read high. How far off they are in normal operation,
asleep between readings, still has to be measured.

The defaults are `DEFAULT_SENSOR_*` in `main/config.h`, read by
`main/app/app_settings.c`. Setup mode (§8) will make them a per-device
setting. A changed setting takes effect after a reboot, which is also when the
discovery messages are sent again, so the entities and the payload always
agree.

---

## 7. Calibration

The probe is capacitive: high output in air, lower in water. Two points define
the curve.

| Point | Value | Status |
|---|---|---|
| Wet, 100 % | **1000 mV** | chosen |
| Dry, 0 % | **2500 mV** | chosen |

Chosen rather than measured, and both ends clamp: the probe reads about 2736 mV
in air, which lands on 0 %, and anything below 1.0 V reads 100 %. For reference,
bring-up measured 2719 mV with the probe held in air - so "dry" on this scale is
slightly wetter than "in air", which is the right way round for a pot of soil.

The millivolts stay worth logging next to the percentage, and `soil_read()`
returns both: a scale whose ends were picked rather than measured can be
re-picked later, and the raw number is what makes that possible after the fact.
The open question is not the electrical range any more but what the numbers mean
in potting mix at working depth - soil never reaches either end of this scale.

The probe's output **falls** as the soil gets wetter: high in air, low in water.
`soil_init()` checks that the dry point is above the wet one and reports
`percent = -1` rather than dividing by a negative span, so a probe wired the
other way round shows up as a missing percentage instead of a plausible wrong
one.

Two further thresholds drive what the screen looks like, in `config.h`:
`SOIL_WARN_PERCENT` (40 %) turns the bar yellow, `SOIL_ALERT_PERCENT`
(20 %) turns the reading and bar red. They are about the plant, so the display
component only ever sees "ok / warn / alert" and decides what that looks like -
the same split as the status LED. Both inherit the calibration's uncertainty: while the wet
point is a placeholder, so is the meaning of "20 %". A failed reading is drawn
neutral, never as an alert nobody can act on.

Between them the mapping is linear and clamped to 0–100 %. That is not
physically exact, but the number is a gardening aid, not an instrument reading,
and a two-point line is honest about what it is.

The moisture and climate icons are grey, using a black-and-white dither because
the panels have no native grey. The battery icon and numeric text are black, or
red for an alert; the charging bolt uses the accent colour.

Calibration values are read from NVS at boot with the compiled-in defaults as a
fallback, so a device with an empty NVS still works and reports plausible
numbers.

---

## 8. Setup mode

Status: step 1 of §8.8 implemented - every setting below is loaded from NVS,
falling back to `main/secrets.h` (network) and `main/config.h` (everything
else), and the log names the source of each value. Nothing writes NVS yet; that
is the setup page, step 2. Everything a user decides about the device is to be
set from a phone, with nothing installed on it, using a QR code on the e-paper
screen.

The goal is a device that can be handed to someone else: it arrives switched
off with its setup screen already on the glass, and one button press and one
camera scan later it is either in their Home Assistant or running as a
stand-alone moisture display.

### 8.1 How it starts

| Trigger | When |
|---|---|
| **Out of the box** | The device was shipped in ship mode with the setup screen already drawn (§8.2). Holding K3 or plugging in USB powers it up, it finds no settings, and setup starts at once. |
| **First start** | No settings saved in NVS, and none compiled in. The device goes straight into setup, with no button needed. |
| **K3, then K2** | K3 wakes the board (it is the only button that can, §2). While the LED blinks blue - the setup window, 3 s - **K2 pressed and held for 3 s** starts setup. The LED turns steady blue as soon as K2 is down and stays blue through the session; released too early, it goes dark and the normal cycle runs. |
| **K3, then K2 twice** | Not setup: in the same window, **two short K2 presses** (each up to 0.7 s, the second within 0.7 s of the first) draw the current settings on the screen as text - name, WiFi network, broker, intervals, deep sleep, soil calibration, battery, optional sensors, LED, firmware version; never a password. The screen stays for 1 minute from when it is drawn, or until K2 is pressed again, then the normal cycle carries on without a restart and redraws the reading. The 2.9" panel has room for fewer lines and shows the first seven. |

Why K2 cannot do this alone: it is on GPIO9, which is not an LP GPIO, so it
cannot wake deep sleep. It is also a strapping pin, so held low at power-on
or a hard reset the chip starts the ROM download mode instead of the firmware.
K2 is only ever read while the firmware is already running. The two-button
sequence also makes an accidental start unlikely. Whether K2 held *during* the
K3 wake would work too depends on whether the strap is re-sampled on a
deep-sleep wake; untested, so not relied on.

The setup window opens only on a K3 wake, never on a timer wake, so it costs
nothing in normal operation; a K3 press costs 3 s more awake time, and the
settings screen up to a minute plus two full refreshes.

Setup entered this way starts from the settings in force: the page shows the
current values, and empty password fields keep the stored passwords. If
nothing is saved within the 10 minutes, nothing is written - the device
restarts and carries on with the settings it had.

A build whose `secrets.h` carries WiFi and MQTT credentials counts as
configured. Development boards therefore keep working as they do today, and
setup only starts by itself on a board flashed without them.

### 8.2 Preparing a device for shipping

1. Flash the firmware without credentials in `secrets.h`.
2. On first boot the device finds no settings. It generates its setup password
   (§8.3), stores it in NVS, and draws the setup screen: QR code, access point
   name, password, and "Hold the button to start".
3. It enters ship mode. The BATFET opens, the cell is disconnected, and the
   board draws essentially nothing in storage.

If USB is still plugged in at step 3, ship mode is refused (§3.2). The firmware
then sleeps with only the `/INT` wake armed. Unplugging USB is a charger event
that pulses `/INT`, and on that wake, with VIN gone, it enters ship mode.

Three properties of the board make this work without any extra part:

* **E-paper keeps its image with no power.** The QR code drawn before shipping
  is still on the glass when the box is opened, months later.
* **Ship mode keeps the cell from draining in storage.** Deep sleep would cost
  ~0.24 mAh a day (§3.5). Ship mode costs essentially nothing.
* **K3 is the button that ends ship mode.** The charger leaves ship mode on a
  press of its TS/MR pin, which is where K3 sits, or when VIN appears. "Hold
  the button to start" is therefore exactly what the hardware does anyway.

### 8.3 What the user sees

1. The device first tries the configured WiFi network. If it cannot connect,
   it opens the WPA2-protected access point `SoilSensor-xxxxxx` (the last
   three MAC bytes, the same suffix as the MQTT device id).
2. **The password is per device, not per session.** It is generated on first
   start and stored in NVS, because a QR code drawn before shipping has to stay
   valid however long the box sits on a shelf. After every successful save a
   new one is generated. A QR code someone photographed, or the one on the
   packaging, then does not open the next setup session.
3. On the configured WiFi the screen shows the setup page's URL as a QR code.
   In access-point mode it first shows a WiFi-join QR code, then changes to the
   page's URL after a phone connects.
4. Open the URL from the QR code or enter the IP address below it in a browser.
5. The page is one form served from flash. It references nothing external,
   because a phone on the device's access point has no internet.
6. **Save** validates the form, writes NVS, shows "saved" on the page and
   restarts the device into normal operation.

The setup screen shows the current IPv4 address in red below the QR code and
“PRESS K2 TO CANCEL” in dithered grey. On a monochrome panel the address is
black instead of red. A fresh K2 press cancels setup without changing settings
and restarts the normal cycle; release K2 first if it was held to enter setup.
A save already in progress may still complete. A press during an e-paper
refresh is remembered and acted on when the refresh finishes.

### 8.4 What can be set

| Group | Setting | Default | Limits |
|---|---|---|---|
| Network | WiFi SSID, password | – | 1–32, 8–63 characters (open networks: empty password) |
| | MQTT host, port | –, 1883 | host required, port 1–65535 |
| | MQTT user, password | empty = anonymous | ≤ 64 characters |
| | **Use without WiFi** | off | a button: saves offline mode (§8.5) instead of WiFi and MQTT |
| Identity | Device name | "Soil Sensor" | 1–32 characters |
| Measurements | Soil temperature, air (§6.3) | on, on | on/off |
| Screen | Temperature and humidity row on the screen | on | on/off; off, or with both sensors off, the moisture number gets the full screen |
| Screen | Battery level in % beside the icon | on | on/off; a linear voltage estimate, as rough as the icon |
| Status LED | What it shows | every state | off / warnings only (low battery, fault) / every state; button feedback (K3 green, K2 window, setup blue) shows in every mode |
| | Brightness | normal (16) | dim 4, normal 16, bright 64; stored as 1–255 |
| Timing | Measurement interval | 5 min | 1–60 min |
| | Publish every n-th measurement | 6 | 1–12 |
| Hardware | Battery capacity | 500 mAh | 100–2000 mAh, charge current = 0.5 C, capped at 1000 mA; until a capacity is saved in setup, 100 mA whatever the default says (`CHARGE_CURRENT_UNCONFIRMED_MA`) |
| Calibration | Battery 0% and 100% voltages | 3200, 4200 mV | 2400–4400 mV, 0% below 100%; these change the estimate, not the ship-mode protection threshold |
| Calibration | Soil dry and wet point | `config.h` | in mV; above the fields the probe reading, live in V once a second, with **Use as dry** / **Use as wet** buttons that copy it into the field |
| Maintenance | – | – | shows firmware version and MAC; **factory reset** clears NVS |

Decisions behind the table:

* **The device name is only a label.** It becomes the Home Assistant device
  name. The MQTT topic and the entity ids stay derived from the MAC, so renaming
  never creates a second device or orphans the history.
* **Soil moisture and the battery have no switch.** Moisture is what the device
  is for, and the battery reading decides whether anything else may run (§2).
* **The display type is not a setting.** Which controller is compiled in is a
  build-time choice (`eink_panel.h`, firmware-architecture.md), because it sets
  the framebuffer format. Making it selectable would mean carrying both drivers
  and a per-pixel branch, and boards with different panels are not planned.
* **The page shows the battery cost of the timing it is given**, as an
  estimated runtime on the configured cell, because interval and publish
  divisor are the two settings that decide whether the cell lasts weeks or
  days (§3.5).
* **The live reading makes calibration a setup task.** The probe in the
  air, "Use as dry"; in water to working depth (or held in a hand), "Use as
  wet"; save. The page also shows what the reading would be in % with the
  two fields as they stand. This replaces the open question of how
  calibration gets into NVS.
* **Passwords are never sent back to the page.** Their fields show "unchanged"
  and are kept unless something is typed.

### 8.5 How it ends

* **Saved:** restart into normal operation. The discovery messages are resent
  on the first publish afterwards, so a renamed device or a switched-off
  sensor shows up in Home Assistant at once. That needs nothing extra: the
  bootloader reloads RTC memory on every reset that is not a deep-sleep wake,
  a software restart included, so the "discovery sent" flag starts cleared.
  The restart skips setup once, through a flag in RTC memory the bootloader
  leaves alone, so a forced setup cannot loop. The settings generation number
  in NVS counts saves and is diagnostic only.
* **Use without WiFi:** saved like any other setting, then restart into
  offline mode.
* **Timeout, 10 minutes without a saved form:** counted from when the setup
  screen is drawn, and again from the first time the page is opened. Then the access point goes down and
  nothing changes. A configured device goes back to its normal cycle. An
  unconfigured one runs in offline mode until setup is started again.
* **Interrupted** (cell pulled, reset): nothing was written until Save, so the
  old settings stand.

**Offline mode** is the normal cycle of §2 without the radio: measure, draw,
sleep. It is a stand-alone moisture display.

| | Offline | With WiFi |
|---|---|---|
| Measuring and display | yes | yes |
| MQTT / Home Assistant | – | yes |
| Battery life | much longer: the radio is the dominant cost (§3.5) | as budgeted |
| Changing settings | K3, then K2 | K3, then K2 |

Without a publish cycle the screen still needs a cadence. It keeps the one it
has now, redrawing every n-th measurement and only when the picture differs, so
offline mode costs the display exactly what the WiFi mode does.

### 8.6 Cost and security

* The access point draws roughly 100 mA, so a full 10-minute session is
  ~17 mAh, about 3 % of the 500 mAh cell. It only runs when someone asked for
  it.
* The access point password is per device and replaced after every successful
  setup. While the device is unconfigured it is on the display, so anyone who
  sees the device before it is set up can join its access point. That is
  accepted: the access point only runs for 10 minutes, and only after someone
  pressed the button or plugged in USB. Standing in front of the device is the
  right level of protection for a plant sensor.
* WiFi and MQTT passwords are stored in NVS in plain text. Encrypting NVS needs
  flash encryption, which is out of scope. Anyone with the board and a USB
  cable can read them, as they can read `secrets.h` from the firmware today.

### 8.7 Open points

* **Whether unplugging USB wakes the board through `/INT`** (§8.2). It is a
  charger event and should pulse `/INT`; untested.
* **How long K3 has to be held to end ship mode.** A charger datasheet value. It
  goes into the "Hold the button to start" text on the screen, ideally as a
  number of seconds.
* **Captive-portal behaviour** differs between iOS and Android versions. If the
  page does not open by itself, the URL under the QR code is the fallback; the
  exact behaviour can only be tested on real phones.
* **Whether setup also offers firmware update** (upload a `.bin` on the same
  page). Useful, but it doubles the flash layout to two OTA slots and is a
  separate decision.

### 8.8 Implementation order

Each step ends with something that can be tried on the board.

1. ✅ **Settings in NVS.** `app_settings.c` loads and saves, falling back to
   `config.h` and `secrets.h`. Test: the log says where each value came from,
   and the device behaves as before. A device that is not configured (no
   network, no offline choice) already runs without the radio and does not
   buffer samples nobody will collect.
2. ✅ **Access point and setup page**, started on a boot that is not a
   deep-sleep wake when the device is not configured, or always with
   `APP_DEBUG_FORCE_SETUP` in `app_run.c`. The setup password is in the serial
   log until the QR code exists. Test: join `SoilSensor-xxxxxx` by hand, open
   `http://192.168.4.1`, save, and the device restarts with the new values.
   Verified on the board: the saved name reached Home Assistant after the
   restart, and kept passwords stayed intact. Learned on the way: a phone
   with mobile data on may send the request out over the mobile network
   (the access point has no internet), and password managers fill both
   password fields unless told not to - the page now opts out of autofill.
   The air reading right after a session is high, because the access point
   heats the board for minutes; it settles after the next sleep.
3. ✅ **QR code on the display**, verified with a phone camera. Drawn
   once the access point is up, as a standard `WIFI:T:WPA;S:…;P:…;;` code
   filling the panel - no text under it yet, the canvas has no font. Once the
   first phone has joined, the screen switches to a second code with the
   page's URL, so the camera opens the page too; it does not switch back.
   Test: the phone camera joins the access point, then opens the page.
4. **Offline mode** and the "Use without WiFi" button. Test: no radio in the
   log, the screen still updates.
5. **First start → setup screen → ship mode** (§8.2). Test: erase the flash,
   watch it draw the screen and switch itself off, wake it with K3.
6. **K3 then K2** - built, not yet verified on hardware. Test: on a
   configured board, K3, then K2 held through the blinking; setup starts with
   the current values on the page; let it time out and the old settings are
   still in force. Still open in this step: **captive portal, and the
   extras** (battery estimate, factory reset). The live probe reading for
   calibration and the status LED setting are built, not yet verified on
   hardware.
7. **K3 then K2 twice: settings screen** - built, not yet verified on
   hardware. Test: on a configured board, K3, then two short K2 presses
   during the blinking; the settings appear, a K2 press (also during the
   refresh) or one minute later the normal reading comes back without a
   restart. A single click or a press of about 1-2 s does nothing.

Where the code goes: `main/app/app_settings.c` loads and saves the settings in
NVS; `main/app/app_setup.c` handles the access
point, DNS and HTTP server; `main/app/app_screen.c` draws the setup screen. The
QR code comes from the `espressif/qrcode` component and is drawn with the
canvas's `fill_rect`, so `components/eink` does not change.

---

## 9. Open decisions

* **Wet calibration point.** Setup mode's "measure now" (§8.4) is how it will
  get into NVS; it still needs the probe in water at working depth. Until then
  the values are compile-time constants.
* **What the display shows in CHARGE WAIT** versus a normal low battery, and
  whether the difference is worth a refresh.
* **Measurement interval under charge.** While on USB the energy argument
  disappears; measuring more often costs nothing and would make bench work far
  less tedious.
* **Battery divider leakage** (hardware README §9). It leaks into the 3.3 V rail
  whenever `BAT_MEAS_EN` is low, and in ship mode the same path is order 35 µA
  into a dead rail — which would dominate the sleep budget in §3.5. Needs
  measuring before the budget means anything.
