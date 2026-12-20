# CLAUDE.md

Pointer file. The real documentation lives in `README.md` and `docs/` — this
only says which of it to read when, plus the few things that are not written
down anywhere else. If something here starts duplicating the docs, delete it
here.

## Read before you edit

* `docs/hardware/hardware-info.md` — **authority on anything electrical**: pins, part
  numbers, rails, charger behaviour. Read it before touching a pin number, an
  ADC channel, a load switch or anything in `main/config.h`.
* `docs/firmware-architecture.md` — **authority on code structure**: layering,
  what belongs in a component vs. in `main`, when a wrapper is worth writing.
  Read it before adding or reshaping anything under `components/`.
* `docs/product-design.md` — **authority on behaviour**: the wake cycle, the
  battery thresholds, intervals, where data lives, what gets reported. Read it
  before touching anything under `main/app/`.
* When they disagree, the hardware document wins on anything electrical, and
  the product-design document wins on behaviour. The loser gets fixed.

## Rules that are easy to break by accident

* **A driver never hardcodes a pin and never opens a shared bus.** Board values
  come from `main/config.h` through the init struct; `main` owns the I²C bus and
  the ADC unit and lends handles out. Only `main/` includes `config.h`.
* **FreeRTOS lives in `main`.** Components are passive and synchronous — no
  tasks, no queues, no priorities inside `components/`. ISRs notify, a
  `main`-owned task does the work.
* **`main/bringup/` is throwaway.** Hardware checks meant to be read in a serial
  log, one `*_test_task.c/.h` pair per question, deleted once answered. The
  durable firmware goes in `main/app/`. Don't grow bringup into the
  application.
* **`main.c` only chooses.** `RUN_BRINGUP` picks `bringup_run()` or `app_run()`;
  each half owns its own buses, tasks and priorities and neither includes the
  other. Put new wiring in the half it belongs to, not back into `main.c`.
  `main/CMakeLists.txt` greps that `#define` and compiles only the selected
  half, so keep it a literal `#define RUN_BRINGUP 0|1` on one line, and expect
  the excluded half not to be compile-checked by a build.
* New source files are globbed via `SRC_DIRS` — they need `idf.py reconfigure`
  before the build sees them.

## Settings come from three places

NVS (written by setup mode) → `main/secrets.h` (network only) → `main/config.h`.
Changing a default in `config.h` does nothing on a board that has the value in
NVS — check the `(NVS)` / `(config.h)` source in the boot log before assuming a
change took effect. A new setting touches: the struct and NVS key in
`app_settings.*` (keys ≤ 15 characters, never renamed — the key is the stored
format), load + save + validation, the form and its parser in `app_setup.c`,
and the table in product-design §8.4.

## Switches that must be back before a commit

The behaviour block at the top of `main/app/app_run.c` holds bench switches.
Before committing: `APP_SOIL_TEST_MODE 0`, `APP_DEBUG_FORCE_SETUP 0`,
`APP_FAKE_BATTERY_MV 0`, `APP_FAKE_USB_ABSENT 0`, and in `main/app/app_setup.c`
`APP_DEBUG_SETUP_PASSWORD ""`. `CHARGER_INT_USE_LP_CORE` in `config.h` is a
board-assembly choice, not a debug switch: 0 only with the 100 nF on /INT.

## Private data

`main/secrets.h` is gitignored and stays that way. No real SSIDs, MACs,
passwords or broker addresses in docs, comments or commit messages. Logs the
user pastes contain them, so carry over the finding, not the log line.

## Generated, do not edit

`build/`, `sdkconfig`, `managed_components/`, `.vscode/` are all gitignored and
regenerated. Configuration that should hold for everybody goes in
`sdkconfig.defaults`; component dependencies go in the component's
`idf_component.yml`.

## Hardware in the loop

There is a real board on a real serial port. Building is safe:

```sh
idf.py build
```

Anything that touches the board — `flash`, `monitor`, `erase-flash`,
`set-target` — **ask first**, and expect the port to change between sessions.
A successful build says nothing about whether the hardware works; only the
serial log does, and the user is the one who can read it. Docs mark a feature
"built, not verified on hardware" until the user has confirmed it in the log;
only then ✅.

## Style

Match the surrounding code: `esp_err_t` returns with `ESP_RETURN_ON_*` from
`esp_check.h`, one `static const char *TAG` per file, `s_` prefix on file-scope
statics, 4-space indent. Comments explain *why* a value or ordering is what it
is — that is the house style, follow it rather than annotating the obvious.
