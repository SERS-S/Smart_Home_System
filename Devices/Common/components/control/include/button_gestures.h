#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BUTTON_GESTURE_NONE = 0,
    BUTTON_GESTURE_SINGLE,
    BUTTON_GESTURE_TRIPLE,
    BUTTON_GESTURE_HOLD,
} button_gesture_t;

typedef struct {
    bool raw_pressed;
    bool pressed;
    bool held;
    bool suppress_clicks;
    uint8_t clicks;
    uint32_t raw_changed_at;
    uint32_t pressed_at;
    uint32_t released_at;
} button_gestures_t;

// Poll with a monotonic millisecond clock. One sequence produces at most one
// gesture; double/four-or-more clicks are deliberately ignored.
button_gesture_t button_gestures_update(button_gestures_t *state, bool pressed, uint32_t now_ms);
