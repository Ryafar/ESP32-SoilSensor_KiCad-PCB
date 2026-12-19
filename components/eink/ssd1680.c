#include "ssd1680.h"

#include "eink_panel.h"

#if EINK_PANEL_SSD1680_BWR

#include <string.h>

#include "eink_driver.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_rom_crc.h"
#include "sdkconfig.h"

static const char *TAG = "ssd1680";

/* Command set, SSD1680 datasheet section 7. Only what this driver uses. */
#define CMD_DRIVER_OUTPUT_CONTROL 0x01
#define CMD_DEEP_SLEEP_MODE 0x10
#define CMD_DATA_ENTRY_MODE 0x11
#define CMD_SW_RESET 0x12
#define CMD_TEMP_SENSOR_CONTROL 0x18
#define CMD_MASTER_ACTIVATION 0x20
#define CMD_DISPLAY_UPDATE_CONTROL_1 0x21
#define CMD_DISPLAY_UPDATE_CONTROL_2 0x22
#define CMD_WRITE_RAM_BLACK_WHITE 0x24
#define CMD_WRITE_RAM_RED 0x26
#define CMD_WRITE_LUT 0x32
#define CMD_BORDER_WAVEFORM 0x3C
#define CMD_SET_RAM_X_RANGE 0x44
#define CMD_SET_RAM_Y_RANGE 0x45
#define CMD_SET_RAM_X_COUNTER 0x4E
#define CMD_SET_RAM_Y_COUNTER 0x4F

/* Display update sequences for 0x22. Bits, MSB first: enable clock, enable
 * analog, load temperature, load LUT, display mode 2, display, disable analog,
 * disable oscillator. All three use mode 1: the datasheet allows RAM
 * ping-pong only in mode 2, and ping-pong would silently swap the two RAM
 * planes between refreshes. */
#define UPDATE_FULL 0xF7     // clock+analog on, load temp + OTP LUT, display, off
#define UPDATE_LOAD_OTP 0xB1 // clock on, load temp + OTP LUT (incl. voltages), clock off
#define UPDATE_PARTIAL 0xC7  // clock+analog on, display with the LUT as loaded, off

/* 0x3C. Full: the border follows LUT1 (white) through the OTP waveform.
 * Partial: the border is held at VCOM, i.e. not driven, so a fast refresh
 * does not leave it a different shade from the last full one. */
#define BORDER_FULL 0x05
#define BORDER_PARTIAL 0x80

#define RESET_HIGH_MS 10
#define RESET_LOW_MS 10
#define RESET_SETTLE_MS 10

/* The full three-colour waveform takes ~15 s at room temperature and longer
 * in the cold. The timeouts catch an absent or miswired panel; they are not
 * meant to police a slow one. */
#define BUSY_TIMEOUT_RESET_MS 2000
#define BUSY_TIMEOUT_LOAD_MS 2000
#define BUSY_TIMEOUT_FULL_MS 60000
#define BUSY_TIMEOUT_PARTIAL_MS 10000

/* ---- Partial-refresh waveform -------------------------------------------
 *
 * 153 bytes for 0x32, layout from datasheet section 6.7 (figure 6-6):
 *
 *   0..59    VS[group n, phase A..D] for LUT0..LUT4, 12 bytes per LUT, one
 *            byte per group, phase A in bits 7:6. 00 VSS, 01 VSH1, 10 VSL,
 *            11 VSH2. LUT4 is VCOM.
 *   60..143  per group: TP[A] TP[B] SR[AB] TP[C] TP[D] SR[CD] RP
 *   144..149 frame rate, two groups per byte
 *   150..152 all-gate-on selection
 *
 * With the previous image in the red RAM, the LUT index is {old, new}:
 *
 *   LUT0  old black -> new black   not driven
 *   LUT1  old black -> new white   VSL
 *   LUT2  old white -> new black   VSH1
 *   LUT3  old white -> new white   not driven
 *
 * Unchanged pixels must stay at VSS, and not only to save the waveform: a red
 * pixel has its black/white bit clear, so it lands in LUT0, and any drive
 * there would pull red particles towards black.
 *
 * Only group 0 phase A is used. The gate and source voltages and VCOM are not
 * part of these 153 bytes: they come from the panel's OTP, loaded together with
 * the temperature just before this table is written (UPDATE_LOAD_OTP), so they
 * stay the panel maker's calibrated values. */
#define LUT_BYTES 153
#define LUT_VS_BYTES_PER_LUT 12
#define LUT_TIMING_OFFSET 60
#define LUT_FRAME_RATE_OFFSET 144
#define VS_PHASE_A_VSH1 0x40
#define VS_PHASE_A_VSL 0x80
/* Frame-rate code for all groups. The datasheet gives the 25-200 Hz range but
 * no table for the code; 0x22 is what the published SSD1680 partial
 * waveforms use. The drive length is tuned in frames, so the rate only scales
 * it. */
#define LUT_FRAME_RATE 0x22

static const uint8_t k_partial_lut[LUT_BYTES] = {
    [1 * LUT_VS_BYTES_PER_LUT] = VS_PHASE_A_VSL,  // LUT1, group 0: drive to white
    [2 * LUT_VS_BYTES_PER_LUT] = VS_PHASE_A_VSH1, // LUT2, group 0: drive to black
    [LUT_TIMING_OFFSET + 0] = CONFIG_SSD1680_PARTIAL_DRIVE_FRAMES, // TP[0A]
    [LUT_FRAME_RATE_OFFSET + 0] = LUT_FRAME_RATE,
    [LUT_FRAME_RATE_OFFSET + 1] = LUT_FRAME_RATE,
    [LUT_FRAME_RATE_OFFSET + 2] = LUT_FRAME_RATE,
    [LUT_FRAME_RATE_OFFSET + 3] = LUT_FRAME_RATE,
    [LUT_FRAME_RATE_OFFSET + 4] = LUT_FRAME_RATE,
    [LUT_FRAME_RATE_OFFSET + 5] = LUT_FRAME_RATE,
};

/* ---- State ---------------------------------------------------------------- */

static epd_bus_handle_t s_bus;

/* Scratch for packing a logical plane into RAM order. */
static uint8_t s_ram_scratch[SSD1680_FRAME_BYTES];

/* What the glass shows, kept across deep sleep: the black/white plane in RAM
 * order (it is the "old" image a partial refresh is computed against) and a
 * checksum of the red plane (a partial refresh cannot change red).
 *
 * The buffer is RTC_NOINIT so it does not cost 4.7 kB of flash image; the
 * flag that says whether it means anything is RTC_DATA, so it reads false
 * after every boot that is not a deep-sleep wake. */
static RTC_NOINIT_ATTR uint8_t s_glass_black_white[SSD1680_FRAME_BYTES];
static RTC_DATA_ATTR uint32_t s_glass_red_crc;
static RTC_DATA_ATTR bool s_glass_known;

static uint32_t plane_crc(const uint8_t *plane)
{
    return esp_rom_crc32_le(0, plane, SSD1680_FRAME_BYTES);
}

/* Landscape row-major frame -> controller RAM order: each logical column x is
 * one RAM row of 16 bytes, logical y running along it MSB first. */
static void pack_ram_plane(const uint8_t *frame, uint8_t *ram)
{
    memset(ram, 0, SSD1680_FRAME_BYTES);
    for (int y = 0; y < SSD1680_HEIGHT; y++) {
        const uint8_t *row = frame + (size_t)y * SSD1680_ROW_BYTES;
        const uint8_t ram_mask = (uint8_t)(0x80u >> (y & 7));
        const size_t ram_column = (size_t)(y >> 3);
        for (int x = 0; x < SSD1680_WIDTH; x++) {
            if (row[x >> 3] & (0x80u >> (x & 7))) {
                ram[(size_t)x * SSD1680_RAM_ROW_BYTES + ram_column] |= ram_mask;
            }
        }
    }
}

/* Points the RAM window at the whole panel and rewinds the counters. Y runs
 * from 295 down to 0, so logical x = 0 lands on the last gate. The X window
 * starts at byte 1 because this panel's first source line is S8. */
static esp_err_t set_full_ram_window(void)
{
    const uint8_t entry_mode[] = {0x01}; // AM = X, Y decrement, X increment
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_DATA_ENTRY_MODE, entry_mode,
                                                  sizeof(entry_mode)),
                        TAG, "data entry mode failed");

    const uint8_t x_range[] = {0x01, SSD1680_RAM_ROW_BYTES};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_SET_RAM_X_RANGE, x_range,
                                                  sizeof(x_range)),
                        TAG, "RAM X range failed");

    const uint8_t y_range[] = {(SSD1680_RAM_HEIGHT - 1) & 0xFF, (SSD1680_RAM_HEIGHT - 1) >> 8,
                               0x00, 0x00};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_SET_RAM_Y_RANGE, y_range,
                                                  sizeof(y_range)),
                        TAG, "RAM Y range failed");

    const uint8_t x_counter[] = {0x01};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_SET_RAM_X_COUNTER, x_counter,
                                                  sizeof(x_counter)),
                        TAG, "RAM X counter failed");

    const uint8_t y_counter[] = {(SSD1680_RAM_HEIGHT - 1) & 0xFF, (SSD1680_RAM_HEIGHT - 1) >> 8};
    return epd_bus_command_with_data(s_bus, CMD_SET_RAM_Y_COUNTER, y_counter, sizeof(y_counter));
}

/* `ram` is already in controller order. */
static esp_err_t write_ram(uint8_t command, const uint8_t *ram)
{
    ESP_RETURN_ON_ERROR(set_full_ram_window(), TAG, "RAM window failed");
    ESP_RETURN_ON_ERROR(epd_bus_command(s_bus, command), TAG, "RAM command 0x%02X failed",
                        command);
    return epd_bus_data(s_bus, ram, SSD1680_FRAME_BYTES);
}

static esp_err_t set_border(uint8_t border)
{
    return epd_bus_command_with_data(s_bus, CMD_BORDER_WAVEFORM, &border, 1);
}

static esp_err_t run_update(uint8_t sequence, int timeout_ms)
{
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_DISPLAY_UPDATE_CONTROL_2, &sequence,
                                                  1),
                        TAG, "update control failed");
    ESP_RETURN_ON_ERROR(epd_bus_command(s_bus, CMD_MASTER_ACTIVATION), TAG,
                        "master activation failed");
    return epd_bus_wait_idle(s_bus, timeout_ms);
}

esp_err_t ssd1680_init(epd_bus_handle_t bus)
{
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_ARG, TAG, "bus is NULL");

    s_bus = bus;
    /* epd_bus_power_on() already waits the 10 ms datasheet 9.1 asks for after
     * VCI comes up. */
    ESP_RETURN_ON_ERROR(epd_bus_power_on(s_bus), TAG, "panel rail failed to come up");
    ESP_RETURN_ON_ERROR(epd_bus_reset(s_bus, RESET_HIGH_MS, RESET_LOW_MS, RESET_SETTLE_MS,
                                      BUSY_TIMEOUT_RESET_MS),
                        TAG, "reset failed");

    ESP_RETURN_ON_ERROR(epd_bus_command(s_bus, CMD_SW_RESET), TAG, "soft reset failed");
    ESP_RETURN_ON_ERROR(epd_bus_wait_idle(s_bus, BUSY_TIMEOUT_RESET_MS), TAG,
                        "controller did not come back from soft reset");

    /* 296 gate lines (MUX = 295), G0 first, interlaced, top to bottom. */
    const uint8_t driver_output[] = {(SSD1680_RAM_HEIGHT - 1) & 0xFF,
                                     (SSD1680_RAM_HEIGHT - 1) >> 8, 0x00};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_DRIVER_OUTPUT_CONTROL, driver_output,
                                                  sizeof(driver_output)),
                        TAG, "driver output control failed");

    ESP_RETURN_ON_ERROR(set_border(BORDER_FULL), TAG, "border waveform failed");

    /* Both RAM planes used as written, all 176 source outputs enabled. */
    const uint8_t update_control[] = {0x00, 0x00};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_DISPLAY_UPDATE_CONTROL_1,
                                                  update_control, sizeof(update_control)),
                        TAG, "display update control failed");

    /* The power-on default (0x48) selects an external I2C sensor this module
     * does not have; without this the OTP waveform is picked for whatever
     * temperature that read returns. */
    const uint8_t temp_sensor[] = {0x80};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_TEMP_SENSOR_CONTROL, temp_sensor,
                                                  sizeof(temp_sensor)),
                        TAG, "temperature sensor select failed");

    ESP_RETURN_ON_ERROR(set_full_ram_window(), TAG, "initial RAM window failed");
    ESP_LOGI(TAG, "SSD1680 ready, %dx%d landscape, black/white/red, glass %s", SSD1680_WIDTH,
             SSD1680_HEIGHT, s_glass_known ? "known" : "unknown");
    return ESP_OK;
}

esp_err_t ssd1680_refresh_full(const uint8_t *black_white, const uint8_t *red)
{
    ESP_RETURN_ON_FALSE(s_bus != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(black_white != NULL, ESP_ERR_INVALID_ARG, TAG, "black/white frame is NULL");
    ESP_RETURN_ON_FALSE(red != NULL, ESP_ERR_INVALID_ARG, TAG, "red frame is NULL");

    /* From here until the refresh completes, the glass is in no known state. */
    s_glass_known = false;

    ESP_RETURN_ON_ERROR(set_border(BORDER_FULL), TAG, "border waveform failed");

    pack_ram_plane(black_white, s_glass_black_white);
    ESP_RETURN_ON_ERROR(write_ram(CMD_WRITE_RAM_BLACK_WHITE, s_glass_black_white), TAG,
                        "black/white plane write failed");

    pack_ram_plane(red, s_ram_scratch);
    ESP_RETURN_ON_ERROR(write_ram(CMD_WRITE_RAM_RED, s_ram_scratch), TAG,
                        "red plane write failed");

    ESP_RETURN_ON_ERROR(run_update(UPDATE_FULL, BUSY_TIMEOUT_FULL_MS), TAG, "full refresh failed");

    s_glass_red_crc = plane_crc(red);
    s_glass_known = true;
    return ESP_OK;
}

bool ssd1680_can_refresh_partial(const uint8_t *black_white, const uint8_t *red)
{
    (void)black_white;
    return s_glass_known && red != NULL && plane_crc(red) == s_glass_red_crc;
}

esp_err_t ssd1680_refresh_partial(const uint8_t *black_white, const uint8_t *red)
{
    ESP_RETURN_ON_FALSE(s_bus != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(black_white != NULL, ESP_ERR_INVALID_ARG, TAG, "black/white frame is NULL");
    ESP_RETURN_ON_FALSE(ssd1680_can_refresh_partial(black_white, red), ESP_ERR_INVALID_STATE, TAG,
                        "glass unknown or red plane changed - needs a full refresh");

    /* Temperature and OTP waveform first: that sets the gate/source voltages
     * and VCOM for the current temperature. Then the LUT itself is replaced. */
    ESP_RETURN_ON_ERROR(run_update(UPDATE_LOAD_OTP, BUSY_TIMEOUT_LOAD_MS), TAG,
                        "OTP waveform load failed");
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_WRITE_LUT, k_partial_lut,
                                                  sizeof(k_partial_lut)),
                        TAG, "LUT write failed");
    ESP_RETURN_ON_ERROR(set_border(BORDER_PARTIAL), TAG, "border waveform failed");

    pack_ram_plane(black_white, s_ram_scratch);

    s_glass_known = false;
    ESP_RETURN_ON_ERROR(write_ram(CMD_WRITE_RAM_RED, s_glass_black_white), TAG,
                        "old image write failed");
    ESP_RETURN_ON_ERROR(write_ram(CMD_WRITE_RAM_BLACK_WHITE, s_ram_scratch), TAG,
                        "new image write failed");
    ESP_RETURN_ON_ERROR(run_update(UPDATE_PARTIAL, BUSY_TIMEOUT_PARTIAL_MS), TAG,
                        "partial refresh failed");

    memcpy(s_glass_black_white, s_ram_scratch, SSD1680_FRAME_BYTES);
    s_glass_known = true;
    return ESP_OK;
}

esp_err_t ssd1680_sleep(void)
{
    ESP_RETURN_ON_FALSE(s_bus != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");

    const uint8_t mode[] = {0x01}; // deep sleep mode 1
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_DEEP_SLEEP_MODE, mode, sizeof(mode)),
                        TAG, "deep sleep failed");
    s_bus = NULL;
    return ESP_OK;
}

const eink_driver_t eink_driver = {
    .busy_active_level = 1,
    .init = ssd1680_init,
    .refresh_full = ssd1680_refresh_full,
    .refresh_partial = ssd1680_refresh_partial,
    .can_refresh_partial = ssd1680_can_refresh_partial,
    .sleep = ssd1680_sleep,
};

#endif /* EINK_PANEL_SSD1680_BWR */
