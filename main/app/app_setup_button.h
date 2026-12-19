#pragma once

#include <stdbool.h>

#define SETUP_BUTTON_STABLE_POLLS 2

typedef struct {
    unsigned released;
    unsigned pressed;
    bool armed;
} setup_button_t;

/* A press only counts after a stable release, so the entry gesture is ignored. */
static inline bool setup_button_update(setup_button_t *button, bool down)
{
    if (!button->armed) {
        button->released = down ? 0 : button->released + 1;
        button->armed = button->released >= SETUP_BUTTON_STABLE_POLLS;
        return false;
    }
    button->pressed = down ? button->pressed + 1 : 0;
    return button->pressed >= SETUP_BUTTON_STABLE_POLLS;
}
