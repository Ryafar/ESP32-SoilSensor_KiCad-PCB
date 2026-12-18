/* Solomon Systech SSD1680 - WeAct Studio 2.9" black/white/red panel.
 *
 * Logical panel: 296x128. The controller stores black/white and red in
 * separate 1 bpp RAM planes with a native 128x296 address orientation. Frames
 * passed to this driver use logical landscape order: row-major from top-left,
 * 37 bytes per row, leftmost pixel in bit 7. A set bit in the black plane
 * means white; a set bit in the red plane means red. Do not set both bits for
 * the same pixel.
 *
 * The driver maps the landscape framebuffer to the controller's RAM
 * orientation. BUSY is active high on this module, so its epd_bus_config_t
 * must set busy_active_level to 1. It owns neither framebuffer nor drawing
 * policy.
 */
#pragma once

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

esp_err_t ssd1680_init(epd_bus_handle_t bus);

/* Writes both colour planes and performs a full refresh. */
esp_err_t ssd1680_refresh(const uint8_t *black_white, const uint8_t *red);

/* Enters deep sleep. Hardware reset and ssd1680_init() are required to wake. */
esp_err_t ssd1680_sleep(void);

#ifdef __cplusplus
}
#endif
