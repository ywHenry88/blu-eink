#pragma once

#include <stdbool.h>
#include <stdint.h>

#define SW1_SETUP_US 2000000
#define SW1_STATUS_US 5000000
#define SW1_DEBOUNCE_US 30000

typedef enum { SW1_NONE, SW1_TAP, SW1_HOLD, SW1_STATUS } sw1_action_t;

typedef struct {
    int64_t pressed_at;
    int64_t released_at;
    int64_t duration;
    bool handled;
} sw1_state_t;

// Poll in setup mode. A hold fires once, and its release must never count as a tap.
static inline sw1_action_t sw1_poll(sw1_state_t *button, bool down, int64_t now)
{
    if (down) {
        button->released_at = 0;
        if (!button->pressed_at) button->pressed_at = now;
        if (!button->handled && now - button->pressed_at >= SW1_STATUS_US) {
            button->handled = true;
            return SW1_STATUS;
        }
        return SW1_NONE;
    }
    if (!button->pressed_at) return SW1_NONE;
    if (!button->released_at) button->released_at = now;
    if (now - button->released_at < SW1_DEBOUNCE_US) return SW1_NONE;

    int64_t duration = button->released_at - button->pressed_at;
    bool valid = !button->handled && duration >= SW1_DEBOUNCE_US;
    *button = (sw1_state_t){.duration=duration};
    if (!valid) return SW1_NONE;
    return duration >= SW1_SETUP_US ? SW1_HOLD : SW1_TAP;
}
