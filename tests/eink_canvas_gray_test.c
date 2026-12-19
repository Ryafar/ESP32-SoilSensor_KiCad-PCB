#include "../components/eink/include/eink_canvas.h"

static bool is_gray_pixel(int x, int y)
{
    const uint8_t *frame = eink_canvas_frame();
#if EINK_PANEL_JD79660_COLOR
    const int shift = 6 - 2 * (x & 3);
    const int color = (frame[y * EINK_CANVAS_ROW_BYTES + (x >> 2)] >> shift) & 3;
    return color == (((x + y) & 1) == 0 ? EINK_BLACK : EINK_WHITE);
#else
    const uint8_t mask = (uint8_t)(0x80u >> (x & 7));
    const int index = y * EINK_CANVAS_ROW_BYTES + (x >> 3);
    const bool white = (frame[index] & mask) != 0;
#if EINK_PANEL_SSD1680_BWR
    if ((eink_canvas_red_frame()[index] & mask) != 0) {
        return false;
    }
#endif
    return white == (((x + y) & 1) != 0);
#endif
}

int main(void)
{
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
    CHECK(eink_canvas_init() == ESP_OK);

    eink_canvas_clear(EINK_RED);
    eink_canvas_fill_rect(-1, -1, 5, 5, EINK_GRAY);
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            CHECK(is_gray_pixel(x, y));
        }
    }

    eink_canvas_clear(EINK_GRAY);
    for (int y = 0; y < EINK_CANVAS_HEIGHT; y++) {
        for (int x = 0; x < EINK_CANVAS_WIDTH; x++) {
            CHECK(is_gray_pixel(x, y));
        }
    }

    eink_canvas_clear(EINK_RED);
    eink_canvas_disc(10, 10, 4, EINK_GRAY);
    eink_canvas_line(8, 8, 12, 12, 1, EINK_GRAY);
    CHECK(is_gray_pixel(10, 10));
    CHECK(is_gray_pixel(10, 11));
    eink_canvas_deinit();
#undef CHECK
    return 0;
}
