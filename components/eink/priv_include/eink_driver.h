/* The seam between eink.c and the controller drivers.
 *
 * Private to the eink component. Every controller file defines exactly one
 * eink_driver_t called eink_driver, inside the same #if that selects it in
 * eink_panel.h, so the linker sees one definition whichever panel is built.
 * eink.c only ever talks to that table: the refresh policy (when to go
 * partial, when to force a full refresh) exists once, and no controller name
 * or register appears in it.
 *
 * Frames are handed over as the canvas holds them. Single-plane panels get
 * `red == NULL` and ignore it; the three-colour panel gets both planes.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "epd_bus.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* Level BUSY sits at while the controller is working. */
    int busy_active_level;

    /* Powers the rail through the bus, resets the controller and runs its init
     * sequence. Leaves the glass untouched. */
    esp_err_t (*init)(epd_bus_handle_t bus);

    /* Full waveform: slow, flashes, clears ghosting. Always available. */
    esp_err_t (*refresh_full)(const uint8_t *frame, const uint8_t *red);

    /* Differential update of what changed since the last refresh. NULL when the
     * controller has no partial mode. */
    esp_err_t (*refresh_partial)(const uint8_t *frame, const uint8_t *red);

    /* Whether refresh_partial can produce this frame correctly right now - for
     * example, only once the driver knows what is on the glass, or only if the
     * change is one its partial waveform can draw. NULL means "whenever
     * refresh_partial exists". Must not touch the bus. */
    bool (*can_refresh_partial)(const uint8_t *frame, const uint8_t *red);

    /* Deep sleep. init() has to run again before anything else. */
    esp_err_t (*sleep)(void);
} eink_driver_t;

/* Defined by the controller selected in eink_panel.h. */
extern const eink_driver_t eink_driver;

#ifdef __cplusplus
}
#endif
