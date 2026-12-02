#include "button_gestures.h"

#define DEBOUNCE_MS 30U
#define CLICK_GAP_MS 350U
#define HOLD_MS 3000U

button_gesture_t button_gestures_update(button_gestures_t *s, bool raw, uint32_t now)
{
    if (raw != s->raw_pressed) {
        s->raw_pressed = raw;
        s->raw_changed_at = now;
    }
    if (raw != s->pressed && (uint32_t)(now - s->raw_changed_at) >= DEBOUNCE_MS) {
        s->pressed = raw;
        if (raw) {
            s->pressed_at = s->raw_changed_at;
            s->held = false;
        } else {
            s->released_at = now;
            if (!s->held && !s->suppress_clicks && s->clicks < 4) {
                ++s->clicks;
            }
        }
    }
    if (s->pressed && raw && !s->held && (uint32_t)(now - s->pressed_at) >= HOLD_MS) {
        s->held = true;
        s->suppress_clicks = true;
        s->clicks = 0;
        return BUTTON_GESTURE_HOLD;
    }
    if (!raw && !s->pressed && (s->clicks || s->suppress_clicks) &&
        (uint32_t)(now - s->released_at) >= CLICK_GAP_MS) {
        button_gesture_t result = BUTTON_GESTURE_NONE;
        if (!s->suppress_clicks) {
            if (s->clicks == 1) result = BUTTON_GESTURE_SINGLE;
            if (s->clicks == 3) result = BUTTON_GESTURE_TRIPLE;
        }
        s->clicks = 0;
        s->suppress_clicks = false;
        return result;
    }
    return BUTTON_GESTURE_NONE;
}
