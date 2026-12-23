#include "app_screen.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "app_battery.h"
#include "app_settings.h"
#include "config.h"
#include "eink_canvas.h"
#include "eink_panel.h"
#include "esp_app_desc.h"
#include "qrcode.h"

/* Screen layout, in pixels on the selected glass. Collected here rather than
 * spread through the drawing code: this is the part that gets nudged when the
 * result is looked at on real hardware, and nudging it should not mean reading
 * the renderer. */
#if EINK_PANEL_SSD1680_BWR
#define MARGIN 8
#define HEADER_Y 8
#define DROP_RADIUS 7
#define DROP_CX (MARGIN + DROP_RADIUS + 4)
#define DROP_CY (HEADER_Y + 2 * DROP_RADIUS)
#define BATTERY_W 38
#define BATTERY_H 20
#define BATTERY_X (EINK_CANVAS_WIDTH - MARGIN - BATTERY_W - 5)
#define BATTERY_Y HEADER_Y
#define BATTERY_WALL 2
#define BATTERY_NUB_W 5
#define BATTERY_NUB_H 10
#define VALUE_Y 27
#define VALUE_DIGIT_W 38
#define VALUE_DIGIT_H 58
#define VALUE_STROKE 8
#define VALUE_GAP 7
#define PERCENT_W 24
#define PERCENT_H 32
#define PERCENT_STROKE 5
#define PERCENT_GAP 6
#define BAR_X MARGIN
#define BAR_Y 96
#define BAR_W (EINK_CANVAS_WIDTH - 2 * MARGIN)
#define BAR_H 24
#define BAR_WALL 2
#define ALERT_FRAME_THICKNESS 4
#else
#define MARGIN 8

#define HEADER_Y 10
#define DROP_RADIUS 11
#define DROP_CX (MARGIN + DROP_RADIUS + 4)
/* The taper is two radii tall and ends at the disc centre, so the centre sits
 * two radii below the top of the icon and the icon is three radii tall. */
#define DROP_CY (HEADER_Y + 2 * DROP_RADIUS)

#define BATTERY_W 46
#define BATTERY_H 24
#define BATTERY_X (EINK_CANVAS_WIDTH - MARGIN - BATTERY_W - 5) // room for the nub
#define BATTERY_Y HEADER_Y
#define BATTERY_WALL 3
#define BATTERY_NUB_W 5
#define BATTERY_NUB_H 10

/* The battery runtime, left of the icon and right-aligned to it, so the
 * number grows leftwards into the empty middle of the header. */
#define BATTERY_TEXT_RIGHT (BATTERY_X - 6)
#define BATTERY_TEXT_Y (HEADER_Y + 2)
#define BATTERY_DIGIT_W 11
#define BATTERY_DIGIT_H 20
#define BATTERY_DIGIT_STROKE 3
#define BATTERY_DIGIT_GAP 2
#define BATTERY_UNIT_GAP 2
#define BATTERY_UNIT_W 9
#define BATTERY_UNIT_STROKE 2

/* The moisture number and bar, in two sizes: the full one fills the screen,
 * the compact one leaves room for the climate row. Both are sized so the
 * widest case - "100%" - still clears the margins, since that is the one that
 * decides the digit width and every narrower reading is centred inside it
 * anyway. Compact is still the largest thing on the glass: moisture is what
 * the device is for. */
typedef struct {
    int value_y;
    int digit_w;
    int digit_h;
    int stroke;
    int gap;
    int percent_w;
    int percent_h;
    int percent_stroke;
    int percent_gap;
    int bar_y;
    int bar_h;
} moisture_layout_t;

static const moisture_layout_t LAYOUT_FULL = {
    .value_y = 62, .digit_w = 40, .digit_h = 78, .stroke = 10, .gap = 9,
    .percent_w = 28, .percent_h = 38, .percent_stroke = 6, .percent_gap = 8,
    .bar_y = 162, .bar_h = 26,
};

static const moisture_layout_t LAYOUT_COMPACT = {
    .value_y = 50, .digit_w = 34, .digit_h = 64, .stroke = 9, .gap = 8,
    .percent_w = 24, .percent_h = 32, .percent_stroke = 5, .percent_gap = 7,
    .bar_y = 124, .bar_h = 18,
};

#define BAR_X MARGIN
#define BAR_W (EINK_CANVAS_WIDTH - 2 * MARGIN)
#define BAR_WALL 3

/* The climate row: soil temperature, air temperature, air humidity, one cell
 * each, left to right. Whole numbers only - a tenth of a degree is below what
 * the sensors' placement can honestly claim (product design §6.3), and two
 * digits are what fits at a readable size. */
#define ROW_Y 156
#define ROW_CELL_W ((EINK_CANVAS_WIDTH - 2 * MARGIN) / 3)
#define ROW_DIGIT_W 15
#define ROW_DIGIT_H 28
#define ROW_STROKE 4
#define ROW_GAP 3
#define ROW_ICON_W 12
/* The widest normal cell, "drop 45%", is 12 + 3 + 33 + 2 + 10 = 60 of the
 * 61 pixels; widening any of these drops the icon from that cell. */
#define ROW_ICON_GAP 3
#define ROW_UNIT_GAP 2
#define ROW_MINUS_W 8
#define ROW_DEGREE_R 4
#define ROW_PERCENT_W 10
#define ROW_PERCENT_H 16
#define ROW_PERCENT_STROKE 2

/* Drawn around everything when the cell is nearly empty. Deliberately loud:
 * this is the one state where the reading on the screen matters less than the
 * fact that the device is about to shut itself off. */
#define ALERT_FRAME_THICKNESS 5
#endif

/* A reading that failed is not dry soil, so it draws in the neutral colour - a
 * broken probe must never show a red alert nobody can act on. */
static eink_color_t moisture_color(int soil_percent)
{
    if (soil_percent < 0) {
        return EINK_BLACK;
    }
    if (soil_percent <= SOIL_ALERT_PERCENT) {
        return EINK_RED;
    }
    if (soil_percent <= SOIL_WARN_PERCENT) {
        return EINK_YELLOW;
    }
    return EINK_BLACK;
    /* On the black/white panel the canvas maps all three to black by itself, so
     * there is no #if here: this file says what it means, and the component
     * decides what the fitted glass can show. */
}

/* A water drop: a disc with a tapered tip, drawn as one span per row so it
 * needs no polygon fill.
 *
 * The taper runs all the way down to the centre of the disc, not to the top of
 * it. Stopping at the top leaves the widest part of the cone sitting on the
 * narrowest part of the sphere, and the icon reads as a triangle balanced on a
 * ball; carrying it to the centre makes the two shapes share a tangent and the
 * outline comes out as one teardrop. */
static void draw_drop(int cx, int cy, int radius, eink_color_t color)
{
    eink_canvas_disc(cx, cy, radius, color);

    const int tip_height = radius * 2;
    for (int row = 0; row < tip_height; row++) {
        const int half = (radius * row) / tip_height;
        eink_canvas_fill_rect(cx - half, cy - tip_height + row, 2 * half + 1, 1, color);
    }
}

static void draw_battery(int x, int y, int percent, bool charging, eink_color_t color)
{
    eink_canvas_rect(x, y, BATTERY_W, BATTERY_H, BATTERY_WALL, color);
    eink_canvas_fill_rect(x + BATTERY_W, y + (BATTERY_H - BATTERY_NUB_H) / 2, BATTERY_NUB_W,
                          BATTERY_NUB_H, color);

    /* The fill sits inside the wall with one pixel of clearance, so a full
     * battery still reads as a filled outline rather than a solid block. */
    const int inset = BATTERY_WALL + 1;
    const int track_w = BATTERY_W - 2 * inset;
    if (percent > 0) {
        eink_canvas_fill_rect(x + inset, y + inset, track_w * percent / 100,
                              BATTERY_H - 2 * inset, color);
    }

    if (charging) {
        /* The white outline keeps the bolt visible over the battery fill. */
        const int cx = x + BATTERY_W / 2;
        const int top = y + 2;
        const int bottom = y + BATTERY_H - 2;
        const int middle = y + BATTERY_H / 2;
        eink_canvas_line(cx + 6, top, cx - 3, middle, 7, EINK_WHITE);
        eink_canvas_line(cx - 3, middle, cx + 4, middle, 7, EINK_WHITE);
        eink_canvas_line(cx + 4, middle, cx - 5, bottom, 7, EINK_WHITE);
        eink_canvas_line(cx + 6, top, cx - 3, middle, 3, EINK_ACCENT);
        eink_canvas_line(cx - 3, middle, cx + 4, middle, 3, EINK_ACCENT);
        eink_canvas_line(cx + 4, middle, cx - 5, bottom, 3, EINK_ACCENT);
    }
}

static void draw_bar(const moisture_layout_t *l, int percent, eink_color_t color)
{
    eink_canvas_rect(BAR_X, l->bar_y, BAR_W, l->bar_h, BAR_WALL, color);
    if (percent <= 0) {
        return;
    }

    const int inset = BAR_WALL + 2;
    const int track_w = BAR_W - 2 * inset;
    eink_canvas_fill_rect(BAR_X + inset, l->bar_y + inset, track_w * percent / 100,
                          l->bar_h - 2 * inset, color);
}

static void draw_battery_runtime(const app_sample_t *sample, eink_color_t color)
{
    const int hours = sample->has_battery_runtime ? sample->battery_runtime_hours : -1;
    const bool days = hours >= 24;
    const int value = days ? hours / 24 : hours;
    const int number_w =
        eink_canvas_number_width(value, BATTERY_DIGIT_W, BATTERY_DIGIT_GAP);
    const int unit_x = BATTERY_TEXT_RIGHT - BATTERY_UNIT_W;
    const int x = unit_x - BATTERY_UNIT_GAP - number_w;

    eink_canvas_number(x, BATTERY_TEXT_Y, BATTERY_DIGIT_W, BATTERY_DIGIT_H,
                       BATTERY_DIGIT_STROKE, BATTERY_DIGIT_GAP, value, color);
    if (hours < 0) {
        return;
    }
    const int middle = BATTERY_TEXT_Y + BATTERY_DIGIT_H / 2;
    const int bottom = BATTERY_TEXT_Y + BATTERY_DIGIT_H;
    const int stroke = BATTERY_UNIT_STROKE;
    eink_canvas_fill_rect(unit_x + (days ? BATTERY_UNIT_W - stroke : 0), BATTERY_TEXT_Y,
                          stroke, BATTERY_DIGIT_H, color);
    eink_canvas_fill_rect(unit_x, middle, BATTERY_UNIT_W, stroke, color);
    eink_canvas_fill_rect(unit_x + (days ? 0 : BATTERY_UNIT_W - stroke), middle,
                          stroke, bottom - middle, color);
    if (days) {
        eink_canvas_fill_rect(unit_x, bottom - stroke, BATTERY_UNIT_W, stroke, color);
    }
}

/* ---------------------------------------------------------------------------
 * Climate row
 * --------------------------------------------------------------------------- */

typedef enum {
    ICON_SOIL_TEMP,
    ICON_AIR_TEMP,
    ICON_HUMIDITY,
} row_icon_t;

typedef enum {
    UNIT_DEGREE,
    UNIT_PERCENT,
} row_unit_t;

/* A thermometer, ROW_DIGIT_H tall: stem and bulb. The soil one has a ground
 * line across the lower stem - "stuck in the soil" - which is the whole
 * difference between the two temperatures at a glance. */
static void draw_thermometer(int x, int y, bool in_ground)
{
    const int cx = x + ROW_ICON_W / 2;
    const int bulb_r = 5;
    const int bulb_cy = y + ROW_DIGIT_H - bulb_r;
    eink_canvas_fill_rect(cx - 2, y, 4, ROW_DIGIT_H - bulb_r, EINK_GRAY);
    eink_canvas_disc(cx, bulb_cy, bulb_r, EINK_GRAY);
    if (in_ground) {
        eink_canvas_fill_rect(x - 1, y + ROW_DIGIT_H / 2, ROW_ICON_W + 2, 2, EINK_GRAY);
    }
}

static void draw_row_icon(int x, int y, row_icon_t icon)
{
    switch (icon) {
    case ICON_SOIL_TEMP:
        draw_thermometer(x, y, true);
        break;
    case ICON_AIR_TEMP:
        draw_thermometer(x, y, false);
        break;
    case ICON_HUMIDITY:
        /* The same drop as the header, small: humidity is water in the air. */
        draw_drop(x + ROW_ICON_W / 2, y + ROW_DIGIT_H - 6, 5, EINK_GRAY);
        break;
    }
}

static int unit_width(row_unit_t unit)
{
    return unit == UNIT_DEGREE ? 2 * ROW_DEGREE_R : ROW_PERCENT_W;
}

static void draw_unit(int x, int y, row_unit_t unit)
{
    if (unit == UNIT_DEGREE) {
        /* A ring: wide enough at radius 4 that the hole survives the panel,
         * unlike the percent sign's rings (see eink_canvas_percent). */
        eink_canvas_disc(x + ROW_DEGREE_R, y + ROW_DEGREE_R, ROW_DEGREE_R, EINK_BLACK);
        eink_canvas_disc(x + ROW_DEGREE_R, y + ROW_DEGREE_R, ROW_DEGREE_R - 2, EINK_WHITE);
    } else {
        eink_canvas_percent(x, y, ROW_PERCENT_W, ROW_PERCENT_H, ROW_PERCENT_STROKE, EINK_BLACK);
    }
}

/* Hundredths to the nearest whole number, half away from zero. */
static int round_centi(int32_t centi)
{
    return centi >= 0 ? (int)((centi + 50) / 100) : -(int)((-centi + 50) / 100);
}

/* One cell: icon, value, unit, centred in the cell. `valid` false draws two
 * dashes - the sensor is on but gave no reading, which is not the same as a
 * value. The icon is dropped when the content would not fit the cell, which
 * only a two-digit frost reading does. */
static void draw_row_cell(int cell, row_icon_t icon, bool valid, int value, row_unit_t unit)
{
    const bool negative = valid && value < 0;
    const int magnitude = negative ? -value : value;
    const int digits = !valid ? 2 : (magnitude >= 10 ? 2 : 1);
    const int number_w = digits * ROW_DIGIT_W + (digits - 1) * ROW_GAP;
    const int value_w = (negative ? ROW_MINUS_W + ROW_GAP : 0) + number_w + ROW_UNIT_GAP +
                        unit_width(unit);

    bool with_icon = true;
    int content_w = ROW_ICON_W + ROW_ICON_GAP + value_w;
    if (content_w > ROW_CELL_W) {
        with_icon = false;
        content_w = value_w;
    }

    int x = MARGIN + cell * ROW_CELL_W + (ROW_CELL_W - content_w) / 2;
    if (with_icon) {
        draw_row_icon(x, ROW_Y, icon);
        x += ROW_ICON_W + ROW_ICON_GAP;
    }
    if (negative) {
        eink_canvas_fill_rect(x, ROW_Y + (ROW_DIGIT_H - ROW_STROKE) / 2, ROW_MINUS_W, ROW_STROKE,
                              EINK_BLACK);
        x += ROW_MINUS_W + ROW_GAP;
    }
    if (valid) {
        eink_canvas_number(x, ROW_Y, ROW_DIGIT_W, ROW_DIGIT_H, ROW_STROKE, ROW_GAP, magnitude,
                           EINK_BLACK);
    } else {
        for (int i = 0; i < digits; i++) {
            eink_canvas_digit(x + i * (ROW_DIGIT_W + ROW_GAP), ROW_Y, ROW_DIGIT_W, ROW_DIGIT_H,
                              ROW_STROKE, -1, EINK_BLACK);
        }
    }
    x += number_w + ROW_UNIT_GAP;
    draw_unit(x, ROW_Y, unit);
}

/* A sensor switched off in the settings leaves its cell empty; one that is on
 * but did not answer shows dashes. The sample cannot tell the two apart (see
 * app_sample.h), the settings can. */
static void draw_climate_row(const app_sample_t *sample)
{
    const app_settings_t *settings = app_settings();

    if (settings->soil_temperature) {
        draw_row_cell(0, ICON_SOIL_TEMP, sample->has_soil_temp,
                      round_centi(sample->soil_temp_centi_c), UNIT_DEGREE);
    }
    if (settings->air) {
        draw_row_cell(1, ICON_AIR_TEMP, sample->has_air, round_centi(sample->air_temp_centi_c),
                      UNIT_DEGREE);
        /* 100 % would be three digits and does not fit the cell; a sensor that
         * reads saturated air is shown as 99, which is what the eye needs. */
        int rh = round_centi(sample->air_rh_centi_pct);
        rh = rh > 99 ? 99 : (rh < 0 ? 0 : rh);
        draw_row_cell(2, ICON_HUMIDITY, sample->has_air, rh, UNIT_PERCENT);
    }
}

/* The small bitmap font below, shared by the setup screen and the low-battery
 * message. */
#define SETUP_FONT_SCALE 2
#define SETUP_FONT_ADVANCE (5 * SETUP_FONT_SCALE)
#define SETUP_FONT_HEIGHT (7 * SETUP_FONT_SCALE)

static void draw_setup_text(const char *text, int y, eink_color_t color);

static void draw_empty_battery_skull(void)
{
    const int short_side = EINK_CANVAS_WIDTH < EINK_CANVAS_HEIGHT
                               ? EINK_CANVAS_WIDTH : EINK_CANVAS_HEIGHT;
    const int radius = short_side / 4;
    const int cx = EINK_CANVAS_WIDTH / 2;
    const int cy = EINK_CANVAS_HEIGHT / 2 - radius / 4;
#if EINK_PANEL_SSD1681_BW
    const eink_color_t detail_color = EINK_WHITE;
#else
    const eink_color_t detail_color = EINK_BLACK;
#endif

    eink_canvas_disc(cx, cy, radius, EINK_ACCENT);
    eink_canvas_fill_rect(cx - 2 * radius / 3, cy + radius / 2,
                          4 * radius / 3, 5 * radius / 6, EINK_ACCENT);
    eink_canvas_disc(cx - radius / 2, cy - radius / 10, radius / 5, detail_color);
    eink_canvas_disc(cx + radius / 2, cy - radius / 10, radius / 5, detail_color);
    for (int row = 0; row < radius / 4; row++) {
        eink_canvas_fill_rect(cx - row / 2, cy + radius / 5 + row, row + 1, 1, detail_color);
    }
    const int mouth_y = cy + 4 * radius / 5;
    eink_canvas_fill_rect(cx - radius / 2, mouth_y, radius, radius / 5, detail_color);
    for (int tooth = -1; tooth <= 1; tooth++) {
        eink_canvas_fill_rect(cx + tooth * radius / 4, mouth_y, radius / 20 + 1,
                              radius / 5, EINK_ACCENT);
    }
    eink_canvas_rect(0, 0, EINK_CANVAS_WIDTH, EINK_CANVAS_HEIGHT, ALERT_FRAME_THICKNESS,
                     EINK_ACCENT);

    /* Centred in the space between the jaw and the frame. */
    const int jaw_bottom = cy + radius / 2 + 5 * radius / 6;
    const int space = EINK_CANVAS_HEIGHT - ALERT_FRAME_THICKNESS - jaw_bottom;
    draw_setup_text("BITTE AUFLADEN", jaw_bottom + (space - SETUP_FONT_HEIGHT) / 2, EINK_ACCENT);
}

void app_screen_draw(const app_sample_t *sample, bool battery_low)
{
    if (sample == NULL) {
        return;
    }

    eink_canvas_clear(EINK_WHITE);
    if (battery_low) {
        draw_empty_battery_skull();
        return;
    }

    draw_drop(DROP_CX, DROP_CY, DROP_RADIUS, EINK_GRAY);
    const app_settings_t *settings = app_settings();
    const int battery_pct = app_battery_percent(sample->battery_mv, settings->battery_empty_mv,
                                                 settings->battery_full_mv);
    draw_battery(BATTERY_X, BATTERY_Y, battery_pct, sample->charging, EINK_BLACK);
    if (settings->screen_battery_runtime) {
        draw_battery_runtime(sample, EINK_BLACK);
    }

    /* The climate row only when it would show something: switched off in the
     * settings, or with both its sensors off, the moisture number gets the
     * whole screen back. */
    const bool climate_row =
        settings->screen_climate && (settings->soil_temperature || settings->air);
    const moisture_layout_t *l = climate_row ? &LAYOUT_COMPACT : &LAYOUT_FULL;

    /* The number and the percent sign are centred as one block, so 8 % and
     * 100 % both sit in the middle instead of the number wandering. */
    const int number_w = eink_canvas_number_width(sample->soil_percent, l->digit_w, l->gap);
    const int block_w = number_w + l->percent_gap + l->percent_w;
    const int block_x = (EINK_CANVAS_WIDTH - block_w) / 2;

    /* Keep text black or red; the bar also shows the yellow warning level. */
    const eink_color_t value_color = moisture_color(sample->soil_percent);
    const eink_color_t text_color = value_color == EINK_YELLOW ? EINK_BLACK : value_color;

    eink_canvas_number(block_x, l->value_y, l->digit_w, l->digit_h, l->stroke, l->gap,
                       sample->soil_percent, text_color);
    eink_canvas_percent(block_x + number_w + l->percent_gap, l->value_y, l->percent_w,
                        l->percent_h, l->percent_stroke, text_color);

    /* An empty outline for "no reading" rather than a bar at zero, which would
     * claim bone-dry soil the sensor never measured. */
    draw_bar(l, sample->soil_percent < 0 ? 0 : sample->soil_percent, value_color);

    if (climate_row) {
        draw_climate_row(sample);
    }
}

/* ---------------------------------------------------------------------------
 * Setup screen
 * --------------------------------------------------------------------------- */

/* The standard asks for four modules of white around the code; two are plenty
 * for a phone camera on a white panel, and every module of margin given back
 * is a pixel more per module. */
#define QR_QUIET_MODULES 2

/* Medium error correction: the panel has no glare problem, but a scuffed or
 * dusty screen in a plant pot is the normal case. Version 6 is far more than a
 * WiFi string needs and caps the encoder's buffers. */
#define QR_MAX_VERSION 6
#define SETUP_TEXT_AREA_H 34

typedef struct {
    char ch;
    uint8_t rows[7];
} setup_glyph_t;

static const setup_glyph_t SETUP_GLYPHS[] = {
    {' ', {0, 0, 0, 0, 0, 0, 0}},
    {'.', {0, 0, 0, 0, 0, 6, 6}},
    {':', {0, 6, 6, 0, 6, 6, 0}},
    {'-', {0, 0, 0, 15, 0, 0, 0}},
    {'_', {0, 0, 0, 0, 0, 0, 15}},
    {'/', {1, 1, 2, 2, 4, 4, 8}},
    {'%', {12, 13, 2, 4, 8, 11, 3}},
    {'+', {0, 4, 4, 15, 4, 4, 0}},
    {'?', {6, 9, 1, 2, 4, 0, 4}},
    {'0', {6, 9, 9, 9, 9, 9, 6}},
    {'1', {2, 6, 2, 2, 2, 2, 7}},
    {'2', {6, 9, 1, 2, 4, 8, 15}},
    {'3', {14, 1, 1, 6, 1, 1, 14}},
    {'4', {2, 6, 10, 10, 15, 2, 2}},
    {'5', {15, 8, 8, 14, 1, 1, 14}},
    {'6', {6, 8, 8, 14, 9, 9, 6}},
    {'7', {15, 1, 2, 2, 4, 4, 4}},
    {'8', {6, 9, 9, 6, 9, 9, 6}},
    {'9', {6, 9, 9, 7, 1, 1, 6}},
    {'A', {6, 9, 9, 15, 9, 9, 9}},
    {'B', {14, 9, 9, 14, 9, 9, 14}},
    {'C', {7, 8, 8, 8, 8, 8, 7}},
    {'D', {14, 9, 9, 9, 9, 9, 14}},
    {'E', {15, 8, 8, 14, 8, 8, 15}},
    {'F', {15, 8, 8, 14, 8, 8, 8}},
    {'G', {7, 8, 8, 11, 9, 9, 7}},
    {'H', {9, 9, 9, 15, 9, 9, 9}},
    {'I', {7, 2, 2, 2, 2, 2, 7}},
    {'J', {1, 1, 1, 1, 1, 9, 6}},
    {'K', {9, 10, 12, 8, 12, 10, 9}},
    {'L', {8, 8, 8, 8, 8, 8, 15}},
    {'M', {9, 15, 15, 9, 9, 9, 9}},
    {'N', {9, 13, 13, 11, 11, 9, 9}},
    {'O', {6, 9, 9, 9, 9, 9, 6}},
    {'P', {14, 9, 9, 14, 8, 8, 8}},
    {'Q', {6, 9, 9, 9, 11, 10, 5}},
    {'R', {14, 9, 9, 14, 12, 10, 9}},
    {'S', {7, 8, 8, 6, 1, 1, 14}},
    {'T', {15, 2, 2, 2, 2, 2, 2}},
    {'U', {9, 9, 9, 9, 9, 9, 6}},
    {'V', {9, 9, 9, 9, 9, 6, 6}},
    {'W', {9, 9, 9, 9, 15, 15, 9}},
    {'X', {9, 9, 6, 6, 6, 9, 9}},
    {'Y', {9, 9, 9, 6, 4, 4, 4}},
    {'Z', {15, 1, 2, 4, 4, 8, 15}},
};

/* Upper case only, 4x7: lower case is drawn as upper case, and anything else
 * the table lacks as '?', so an SSID with an odd character still shows where
 * it is instead of silently losing it. */
static const setup_glyph_t *find_glyph(char c)
{
    const char upper = (char)toupper((unsigned char)c);
    const setup_glyph_t *fallback = NULL;
    for (size_t i = 0; i < sizeof(SETUP_GLYPHS) / sizeof(SETUP_GLYPHS[0]); i++) {
        if (SETUP_GLYPHS[i].ch == upper) {
            return &SETUP_GLYPHS[i];
        }
        if (SETUP_GLYPHS[i].ch == '?') {
            fallback = &SETUP_GLYPHS[i];
        }
    }
    return fallback;
}

/* Left-aligned at x; characters past the right edge are not drawn. */
static void draw_text_at(int x, int y, const char *text, eink_color_t color)
{
    for (; *text != '\0' && x + SETUP_FONT_ADVANCE <= EINK_CANVAS_WIDTH + SETUP_FONT_SCALE;
         text++, x += SETUP_FONT_ADVANCE) {
        const setup_glyph_t *glyph = find_glyph(*text);
        for (int row = 0; row < 7; row++) {
            for (int col = 0; col < 4; col++) {
                if (!(glyph->rows[row] & (1U << (3 - col)))) {
                    continue;
                }
                eink_canvas_fill_rect(x + col * SETUP_FONT_SCALE, y + row * SETUP_FONT_SCALE,
                                      SETUP_FONT_SCALE, SETUP_FONT_SCALE, color);
            }
        }
    }
}

/* Centred; a text wider than the panel starts at the left edge instead. */
static void draw_setup_text(const char *text, int y, eink_color_t color)
{
    const int width = (int)strlen(text) * SETUP_FONT_ADVANCE - SETUP_FONT_SCALE;
    const int x = width < EINK_CANVAS_WIDTH ? (EINK_CANVAS_WIDTH - width) / 2 : 0;
    draw_text_at(x, y, text, color);
}

static void draw_qr(esp_qrcode_handle_t qr, void *user_data)
{
    bool *drawn = user_data;
    const int size = esp_qrcode_get_size(qr);
    /* Integer scale only: a module that is 5 pixels here and 6 there is a
     * code some phones refuse to read. */
    const int qr_height = EINK_CANVAS_HEIGHT - SETUP_TEXT_AREA_H;
    const int short_side = EINK_CANVAS_WIDTH < qr_height ? EINK_CANVAS_WIDTH : qr_height;
    const int scale = short_side / (size + 2 * QR_QUIET_MODULES);
    if (scale < 1) {
        return;
    }
    const int qr_pixels = size * scale;
    const int origin_x = (EINK_CANVAS_WIDTH - qr_pixels) / 2;
    const int origin_y = (qr_height - qr_pixels) / 2;

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (esp_qrcode_get_module(qr, x, y)) {
                eink_canvas_fill_rect(origin_x + x * scale, origin_y + y * scale, scale, scale,
                                      EINK_BLACK);
            }
        }
    }
    *drawn = true;
}

esp_err_t app_screen_draw_setup(const char *qr_text, const char *ip)
{
    if (qr_text == NULL || ip == NULL || ip[0] == '\0' || strlen(ip) > 15 ||
        strspn(ip, "0123456789.") != strlen(ip)) {
        return ESP_ERR_INVALID_ARG;
    }
    eink_canvas_clear(EINK_WHITE);

    bool drawn = false;
    esp_qrcode_config_t config = {
        .display_func_with_cb = draw_qr,
        .max_qrcode_version = QR_MAX_VERSION,
        .qrcode_ecc_level = ESP_QRCODE_ECC_MED,
        .user_data = &drawn,
    };
    const esp_err_t err = esp_qrcode_generate(&config, qr_text);
    if (err != ESP_OK) {
        return err;
    }
    if (!drawn) {
        return ESP_ERR_INVALID_SIZE;
    }
    draw_setup_text(ip, EINK_CANVAS_HEIGHT - 32, EINK_ACCENT);
    draw_setup_text("PRESS K2 TO CANCEL", EINK_CANVAS_HEIGHT - 16, EINK_GRAY);
    return ESP_OK;
}

/* The settings overview (product design §8.1): one line per setting, the most
 * useful first, because the 2.9" panel has room for fewer lines than the
 * 1.54" one and simply ends earlier. 15 px a line leaves one pixel between
 * the 14 px glyphs - tight, but it is what fits the list on 200 px. Passwords
 * never appear; the network lines are names only. */
#define SETTINGS_LINE_PITCH 15
#define SETTINGS_TOP 3
#define SETTINGS_LEFT 4
#define SETTINGS_MAX_LINES 14
#define SETTINGS_LINE_LEN 32

static const char *on_off(bool on)
{
    return on ? "ON" : "OFF";
}

/* "mqtt://host:1883" -> "host:1883": the scheme is the same on every device
 * and costs seven of nineteen characters. */
static const char *strip_scheme(const char *uri)
{
    const char *sep = strstr(uri, "://");
    return sep != NULL ? sep + 3 : uri;
}

void app_screen_draw_settings(void)
{
    const app_settings_t *s = app_settings();
    char lines[SETTINGS_MAX_LINES][SETTINGS_LINE_LEN];
    int n = 0;

    snprintf(lines[n++], SETTINGS_LINE_LEN, "NAME %.20s", s->device_name[0] ? s->device_name : "-");
    if (s->offline) {
        snprintf(lines[n++], SETTINGS_LINE_LEN, "WIFI OFF");
    } else {
        snprintf(lines[n++], SETTINGS_LINE_LEN, "WIFI %.20s", s->wifi_ssid[0] ? s->wifi_ssid : "-");
        snprintf(lines[n++], SETTINGS_LINE_LEN, "MQTT %s",
                 s->mqtt_uri[0] ? strip_scheme(s->mqtt_uri) : "-");
    }
    snprintf(lines[n++], SETTINGS_LINE_LEN, "MEASURE %" PRIu32 " S", s->interval_s);
    if (!s->offline) {
        snprintf(lines[n++], SETTINGS_LINE_LEN, "PUBLISH EVERY %" PRIu32, s->publish_every);
    }
    snprintf(lines[n++], SETTINGS_LINE_LEN, "DEEP SLEEP %s", on_off(s->deep_sleep));
    snprintf(lines[n++], SETTINGS_LINE_LEN, "DRY %" PRId32 " WET %" PRId32, s->soil_dry_mv,
             s->soil_wet_mv);
    snprintf(lines[n++], SETTINGS_LINE_LEN, "BATTERY %" PRIu32 " MAH%s", s->battery_mah,
             s->battery_confirmed ? "" : "?");
    snprintf(lines[n++], SETTINGS_LINE_LEN, "BAT MV %" PRId32 "-%" PRId32, s->battery_empty_mv,
             s->battery_full_mv);
    snprintf(lines[n++], SETTINGS_LINE_LEN, "AIR %s SOIL T %s", on_off(s->air),
             on_off(s->soil_temperature));
    snprintf(lines[n++], SETTINGS_LINE_LEN, "LED %s %" PRIu32,
             s->led_mode == APP_LED_OFF ? "OFF" : s->led_mode == APP_LED_WARNINGS ? "WARN" : "ALL",
             s->led_brightness);
    snprintf(lines[n++], SETTINGS_LINE_LEN, "FW %.24s", esp_app_get_description()->version);

    eink_canvas_clear(EINK_WHITE);
    /* Everything above the footer line; what does not fit is left out. */
    const int footer_y = EINK_CANVAS_HEIGHT - SETUP_FONT_HEIGHT - 1;
    int y = SETTINGS_TOP;
    for (int i = 0; i < n && y + SETUP_FONT_HEIGHT <= footer_y - 1; i++) {
        draw_text_at(SETTINGS_LEFT, y, lines[i], EINK_BLACK);
        y += SETTINGS_LINE_PITCH;
    }
    draw_setup_text("PRESS K2 TO CLOSE", footer_y, EINK_ACCENT);
}
