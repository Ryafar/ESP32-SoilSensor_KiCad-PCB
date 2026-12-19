#include "../main/app/app_screen.h"
#include "../main/app/app_settings.h"
#include "../components/eink/include/eink_canvas.h"

#if EINK_PANEL_JD79660_COLOR
static const app_settings_t settings = {
    .soil_temperature = true,
    .air = true,
    .screen_climate = true,
    .screen_battery_runtime = true,
    .battery_empty_mv = 3200,
    .battery_full_mv = 4200,
};

const app_settings_t *app_settings(void)
{
    return &settings;
}

static eink_color_t pixel(int x, int y)
{
    const uint8_t byte = eink_canvas_frame()[y * EINK_CANVAS_ROW_BYTES + (x >> 2)];
    return (eink_color_t)((byte >> (6 - 2 * (x & 3))) & 3);
}

static bool gray_icon(int x0, int y0, int width, int height)
{
    int black_pixels = 0;
    for (int y = y0; y < y0 + height; y++) {
        for (int x = x0; x < x0 + width; x++) {
            const eink_color_t color = pixel(x, y);
            if (color == EINK_BLACK && ((x + y) & 1) == 0) {
                black_pixels++;
            } else if (color != EINK_WHITE) {
                return false;
            }
        }
    }
    return black_pixels >= 10;
}
#endif

int main(void)
{
#if EINK_PANEL_JD79660_COLOR
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
    CHECK(eink_canvas_init() == ESP_OK);
    app_sample_t sample = {
        .soil_percent = 10,
        .battery_mv = 3700,
        .has_battery_runtime = true,
        .battery_runtime_hours = 20,
        .charging = true,
        .has_soil_temp = true,
        .soil_temp_centi_c = 2300,
        .has_air = true,
        .air_temp_centi_c = 2200,
        .air_rh_centi_pct = 4500,
    };
    app_screen_draw(&sample, true);
    CHECK(pixel(100, 50) == EINK_RED);   // skull
    CHECK(pixel(75, 83) == EINK_BLACK);  // eye socket
    CHECK(pixel(125, 83) == EINK_BLACK); // other eye socket
    CHECK(pixel(95, 128) == EINK_BLACK); // mouth
    CHECK(pixel(0, 0) == EINK_RED);      // low-battery border
    CHECK(pixel(33, 168) == EINK_RED);   // "BITTE AUFLADEN": top of the B
    CHECK(pixel(31, 168) == EINK_WHITE); // B has no pixel in its top-left corner
    CHECK(pixel(31, 170) == EINK_RED);   // B stem

    app_screen_draw(&sample, false);
    CHECK(gray_icon(12, 10, 23, 34));   // header drop
    CHECK(pixel(141, 10) == EINK_BLACK); // battery outline
    CHECK(pixel(145, 15) == EINK_BLACK); // battery fill
    CHECK(pixel(170, 12) == EINK_RED);  // charging bolt
    CHECK(gray_icon(8, 156, 14, 28));   // soil thermometer
    CHECK(gray_icon(70, 156, 12, 28));  // air thermometer
    CHECK(gray_icon(130, 168, 12, 16)); // humidity drop
    CHECK(pixel(72, 60) == EINK_RED);   // moisture value
    CHECK(pixel(101, 12) == EINK_BLACK); // battery runtime
    CHECK(pixel(117, 21) == EINK_WHITE); // 20h: second digit is zero
    CHECK(pixel(126, 12) == EINK_BLACK); // hours: left ascender
    CHECK(pixel(133, 12) == EINK_WHITE);
    CHECK(pixel(25, 156) == EINK_BLACK); // climate value

    sample.soil_percent = 60;
    app_screen_draw(&sample, false);
    CHECK(pixel(141, 10) == EINK_BLACK); // normal battery outline
    CHECK(pixel(145, 15) == EINK_BLACK); // normal battery fill
    CHECK(pixel(170, 12) == EINK_RED);   // charging bolt stays red

    sample.charging = false;
    app_screen_draw(&sample, false);
    CHECK(pixel(141, 10) == EINK_BLACK); // battery without charging bolt
    CHECK(pixel(47, 50) == EINK_BLACK); // normal moisture value
    CHECK(pixel(101, 12) == EINK_BLACK); // normal battery runtime

    sample.battery_runtime_hours = 72;
    app_screen_draw(&sample, false);
    CHECK(pixel(101, 12) == EINK_WHITE); // 3d: one digit
    CHECK(pixel(117, 21) == EINK_BLACK); // 3d: middle segment
    CHECK(pixel(126, 12) == EINK_WHITE); // days: right ascender
    CHECK(pixel(133, 12) == EINK_BLACK);

    sample.has_battery_runtime = false;
    app_screen_draw(&sample, false);
    CHECK(pixel(126, 12) == EINK_WHITE); // unknown: no unit
    CHECK(pixel(133, 12) == EINK_WHITE);
    CHECK(pixel(101, 21) == EINK_BLACK); // unknown: dashes

    sample.soil_percent = 30;
    app_screen_draw(&sample, false);
    CHECK(pixel(47, 50) == EINK_BLACK); // warning text remains black
    CHECK(pixel(8, 124) == EINK_YELLOW); // warning bar remains yellow
    eink_canvas_deinit();
#undef CHECK
#endif
    return 0;
}
