#include "ssd1680.h"

#include <string.h>

#include "eink_panel.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#if EINK_PANEL_SSD1680_BWR

static const char *TAG = "ssd1680";

#define CMD_DRIVER_OUTPUT_CONTROL 0x01
#define CMD_DEEP_SLEEP_MODE 0x10
#define CMD_DATA_ENTRY_MODE 0x11
#define CMD_SW_RESET 0x12
#define CMD_MASTER_ACTIVATION 0x20
#define CMD_DISPLAY_UPDATE_CONTROL_1 0x21
#define CMD_WRITE_RAM_BLACK_WHITE 0x24
#define CMD_WRITE_RAM_RED 0x26
#define CMD_BORDER_WAVEFORM 0x3C
#define CMD_SET_RAM_X_RANGE 0x44
#define CMD_SET_RAM_Y_RANGE 0x45
#define CMD_SET_RAM_X_COUNTER 0x4E
#define CMD_SET_RAM_Y_COUNTER 0x4F

#define RESET_HIGH_MS 10
#define RESET_LOW_MS 10
#define RESET_SETTLE_MS 10
#define BUSY_TIMEOUT_RESET_MS 2000
#define BUSY_TIMEOUT_REFRESH_MS 60000
#define PANEL_POWER_SETTLE_MS 100

static epd_bus_handle_t s_bus;
static uint8_t s_ram_frame[SSD1680_FRAME_BYTES];

static void delay_ms(int ms)
{
    const TickType_t ticks = pdMS_TO_TICKS(ms);
    vTaskDelay(ticks == 0 ? 1 : ticks);
}

static esp_err_t set_full_ram_window(void)
{
    const uint8_t entry_mode[] = {0x01}; // Y decrement, X increment
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_DATA_ENTRY_MODE, entry_mode,
                                                  sizeof(entry_mode)),
                        TAG, "data entry mode failed");

    /* The vendor panel addresses 128 RAM pixels as 16 packed X bytes and
     * scans 296 Y lines from 295 down to 0. */
    const uint8_t x_range[] = {0x01, 0x10};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_SET_RAM_X_RANGE, x_range,
                                                  sizeof(x_range)),
                        TAG, "RAM X range failed");

    const uint8_t y_range[] = {0x27, 0x01, 0x00, 0x00};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_SET_RAM_Y_RANGE, y_range,
                                                  sizeof(y_range)),
                        TAG, "RAM Y range failed");

    const uint8_t x_counter[] = {0x01};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_SET_RAM_X_COUNTER, x_counter,
                                                  sizeof(x_counter)),
                        TAG, "RAM X counter failed");

    const uint8_t y_counter[] = {0x27, 0x01};
    return epd_bus_command_with_data(s_bus, CMD_SET_RAM_Y_COUNTER, y_counter,
                                     sizeof(y_counter));
}

static void pack_ram_frame(const uint8_t *frame)
{
    memset(s_ram_frame, 0, sizeof(s_ram_frame));
    for (int y = 0; y < SSD1680_HEIGHT; y++) {
        for (int x = 0; x < SSD1680_WIDTH; x++) {
            const uint8_t source_mask = (uint8_t)(0x80u >> (x & 7));
            const size_t source_index = (size_t)y * SSD1680_ROW_BYTES + (x >> 3);
            if ((frame[source_index] & source_mask) != 0) {
                const size_t ram_index = (size_t)x * SSD1680_RAM_ROW_BYTES + (y >> 3);
                s_ram_frame[ram_index] |= (uint8_t)(0x80u >> (y & 7));
            }
        }
    }
}

static esp_err_t write_plane(uint8_t command, const uint8_t *frame)
{
    pack_ram_frame(frame);
    ESP_RETURN_ON_ERROR(set_full_ram_window(), TAG, "RAM window failed");
    ESP_RETURN_ON_ERROR(epd_bus_command(s_bus, command), TAG, "RAM command 0x%02X failed",
                        command);
    return epd_bus_data(s_bus, s_ram_frame, sizeof(s_ram_frame));
}

esp_err_t ssd1680_init(epd_bus_handle_t bus)
{
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_ARG, TAG, "bus is NULL");

    s_bus = bus;
    ESP_RETURN_ON_ERROR(epd_bus_power_on(s_bus), TAG, "panel rail failed to come up");
    delay_ms(PANEL_POWER_SETTLE_MS);
    ESP_RETURN_ON_ERROR(epd_bus_reset(s_bus, RESET_HIGH_MS, RESET_LOW_MS, RESET_SETTLE_MS,
                                      BUSY_TIMEOUT_RESET_MS),
                        TAG, "reset failed");

    ESP_RETURN_ON_ERROR(epd_bus_command(s_bus, CMD_SW_RESET), TAG, "soft reset failed");
    ESP_RETURN_ON_ERROR(epd_bus_wait_idle(s_bus, BUSY_TIMEOUT_RESET_MS), TAG,
                        "controller did not come back from soft reset");

    const uint8_t driver_output[] = {(SSD1680_RAM_HEIGHT - 1) & 0xFF,
                                     (SSD1680_RAM_HEIGHT - 1) >> 8, 0x00};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_DRIVER_OUTPUT_CONTROL, driver_output,
                                                  sizeof(driver_output)),
                        TAG, "driver output control failed");

    const uint8_t border[] = {0x05};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_BORDER_WAVEFORM, border,
                                                  sizeof(border)),
                        TAG, "border waveform failed");

    const uint8_t update_control[] = {0x00, 0x00};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_DISPLAY_UPDATE_CONTROL_1,
                                                  update_control, sizeof(update_control)),
                        TAG, "display update control failed");

    ESP_RETURN_ON_ERROR(set_full_ram_window(), TAG, "initial RAM window failed");
    ESP_LOGI(TAG, "SSD1680 ready, %dx%d landscape, black/white/red", SSD1680_WIDTH,
             SSD1680_HEIGHT);
    return ESP_OK;
}

esp_err_t ssd1680_refresh(const uint8_t *black_white, const uint8_t *red)
{
    ESP_RETURN_ON_FALSE(s_bus != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(black_white != NULL, ESP_ERR_INVALID_ARG, TAG, "black/white frame is NULL");
    ESP_RETURN_ON_FALSE(red != NULL, ESP_ERR_INVALID_ARG, TAG, "red frame is NULL");

    ESP_RETURN_ON_ERROR(write_plane(CMD_WRITE_RAM_BLACK_WHITE, black_white), TAG,
                        "black/white plane write failed");
    ESP_RETURN_ON_ERROR(write_plane(CMD_WRITE_RAM_RED, red), TAG, "red plane write failed");
    ESP_RETURN_ON_ERROR(epd_bus_command(s_bus, CMD_MASTER_ACTIVATION), TAG,
                        "display refresh failed");
    return epd_bus_wait_idle(s_bus, BUSY_TIMEOUT_REFRESH_MS);
}

esp_err_t ssd1680_sleep(void)
{
    ESP_RETURN_ON_FALSE(s_bus != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");

    const uint8_t mode[] = {0x01};
    ESP_RETURN_ON_ERROR(epd_bus_command_with_data(s_bus, CMD_DEEP_SLEEP_MODE, mode, sizeof(mode)),
                        TAG, "deep sleep failed");
    s_bus = NULL;
    return ESP_OK;
}

#endif /* EINK_PANEL_SSD1680_BWR */
