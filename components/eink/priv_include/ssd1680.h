/* Solomon Systech SSD1680 - WeAct Studio 2.9" black/white/red panel.
 *
 * Register flow from the SSD1680 datasheet (Rev 0.14, docs/datasheets/
 * SSD1680.pdf), section 9.1 "General operation flow" and the command table in
 * section 7.
 *
 * Logical panel: 296x128. The controller stores black/white and red in
 * separate 1 bpp RAM planes with a native 128x296 address orientation. Frames
 * passed to this driver use logical landscape order: row-major from top-left,
 * 37 bytes per row, leftmost pixel in bit 7. A set bit in the black plane
 * means white; a set bit in the red plane means red (datasheet table 6-4). A
 * red pixel must have its black-plane bit clear - the partial refresh relies
 * on it, see below.
 *
 * Two refresh modes:
 *
 *   Full     the panel's own three-colour waveform from OTP (0x22 = 0xF7).
 *            Draws red, clears ghosting, takes ~15 s and flashes.
 *   Partial  a black/white-only waveform written by the MCU (0x32). The red
 *            RAM is loaded with the previous black/white image, so the four
 *            LUTs select on {old, new}: only pixels that change are driven,
 *            unchanged ones - including every red pixel - get no voltage at
 *            all. It cannot draw or erase red, so a frame whose red plane
 *            differs from the one on the glass is refused (see
 *            ssd1680_can_refresh_partial) and must go full.
 *
 * The image on the glass is remembered in RTC memory, so a partial refresh is
 * still possible after the MCU slept and the panel rail was cut - the glass
 * keeps its picture, and the driver knows what it was.
 *
 * BUSY is active high. The driver owns neither framebuffer nor refresh policy.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "epd_bus.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SSD1680_WIDTH 296
#define SSD1680_HEIGHT 128
#define SSD1680_ROW_BYTES (SSD1680_WIDTH / 8)
#define SSD1680_FRAME_BYTES (SSD1680_ROW_BYTES * SSD1680_HEIGHT)
#define SSD1680_RAM_WIDTH 128
#define SSD1680_RAM_HEIGHT 296
#define SSD1680_RAM_ROW_BYTES (SSD1680_RAM_WIDTH / 8)

#if SSD1680_FRAME_BYTES != (SSD1680_RAM_ROW_BYTES * SSD1680_RAM_HEIGHT)
#error "SSD1680 logical and controller frame sizes must match"
#endif

/* Powers the rail, resets the controller and runs the init sequence. */
esp_err_t ssd1680_init(epd_bus_handle_t bus);

/* Writes both planes and runs the full three-colour waveform. */
esp_err_t ssd1680_refresh_full(const uint8_t *black_white, const uint8_t *red);

/* Black/white differential update against the image last refreshed. `red` is
 * only checked, never written: it has to match the glass. */
esp_err_t ssd1680_refresh_partial(const uint8_t *black_white, const uint8_t *red);

/* True if a full refresh has put a known image on the glass and `red` is the
 * same red plane that image had. Touches no hardware. */
bool ssd1680_can_refresh_partial(const uint8_t *black_white, const uint8_t *red);

/* Enters deep sleep. Hardware reset and ssd1680_init() are required to wake. */
esp_err_t ssd1680_sleep(void);

#ifdef __cplusplus
}
#endif
