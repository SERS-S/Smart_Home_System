#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "esp_log.h"


#define CONNECTED_BIT BIT0
static EventGroupHandle_t connected_event_group;

#define DELAY 50
#define POLLING_TIME 1500

#define BTN_DEBOUNCE_MS          30
#define BTN_DOUBLE_CLICK_GAP_MS  350
#define BTN_HOLD_MS              3000

static const char *TAG = "control";

typedef enum {
    BTN_STATE_IDLE = 0,
    BTN_STATE_DEBOUNCE_PRESS_1,
    BTN_STATE_PRESSED_1,
    BTN_STATE_DEBOUNCE_RELEASE_1,
    BTN_STATE_WAIT_SECOND_PRESS,
    BTN_STATE_DEBOUNCE_PRESS_2,
    BTN_STATE_PRESSED_2,
    BTN_STATE_WAIT_RELEASE,
} btn_fsm_state_t;

static void clear_bits(void)
{
    xEventGroupClearBits(
        connected_event_group,
        CONNECTED_BIT
    );
}

static void set_bits(void)
{
    xEventGroupSetBits(
        connected_event_group,
        CONNECTED_BIT
    );
}

bool bits_is_set(void)
{
    EventBits_t bits = xEventGroupGetBits(connected_event_group);
    return (bits & CONNECTED_BIT) != 0;
}

void control_set_online(bool online)
{
    if (connected_event_group == NULL) {
        return;
    }

    if (online) {
        set_bits();
    } else {
        clear_bits();
    }
}

void init_event_group(void (* set_callback)(void))
{
    connected_event_group = xEventGroupCreate();

    if (connected_event_group == NULL) {
        ESP_LOGE(
            TAG,
            "Failed to create event group"
        );
    }

    set_bits();
    set_callback();
}

void wait_bits(void)
{
    xEventGroupWaitBits(
        connected_event_group,
        CONNECTED_BIT,
        pdFALSE,       // Не очищать бит после ожидания.
        pdTRUE,        // Ждать все указанные биты.
        portMAX_DELAY  // Ждать бесконечно.
    );
}

void do_control(
    bool (* condition)(void),
    void (* clear_callback)(void),
    void (* set_callback)(void)
)
{
    if (condition()) {
        int cnt = POLLING_TIME;

        while (cnt != 0) {
            if (!condition()) {
                break;
            }
            vTaskDelay(
                pdMS_TO_TICKS(DELAY)
            );
            cnt -= DELAY;
        }

        while (condition()) {}

        if (cnt == 0) {
            ESP_LOGI("BUTTON", "Button held");

            if (bits_is_set()) {
                clear_bits();

                clear_callback();
            } else {
                set_bits();

                set_callback();
            }
        }
    }
}

void control_button_fsm(
    bool (*condition)(void),
    void (*single_click_cb)(void),
    void (*double_click_cb)(void),
    void (*hold_cb)(void)
)
{
    if (condition == NULL) {
        return;
    }

    static btn_fsm_state_t state = BTN_STATE_IDLE;
    static TickType_t press_start_tick = 0;
    static TickType_t release_tick = 0;

    bool pressed = condition();
    TickType_t now = xTaskGetTickCount();

    switch (state) {
        case BTN_STATE_IDLE:
            if (pressed) {
                press_start_tick = now;
                state = BTN_STATE_DEBOUNCE_PRESS_1;
            }
            break;

        case BTN_STATE_DEBOUNCE_PRESS_1:
            if (!pressed) {
                state = BTN_STATE_IDLE;
            } else if ((now - press_start_tick) >= pdMS_TO_TICKS(BTN_DEBOUNCE_MS)) {
                state = BTN_STATE_PRESSED_1;
            }
            break;

        case BTN_STATE_PRESSED_1:
            if (pressed) {
                if ((now - press_start_tick) >= pdMS_TO_TICKS(BTN_HOLD_MS)) {
                    ESP_LOGI(TAG, "Button hold (3s)");
                    if (hold_cb != NULL) {
                        hold_cb();
                    }
                    release_tick = now;
                    state = BTN_STATE_WAIT_RELEASE;
                }
            } else {
                release_tick = now;
                // В выключенном режиме клики не обрабатываем — сразу ждём отпускания
                if (single_click_cb == NULL && double_click_cb == NULL) {
                    state = BTN_STATE_WAIT_RELEASE;
                } else {
                    state = BTN_STATE_DEBOUNCE_RELEASE_1;
                }
            }
            break;

        case BTN_STATE_DEBOUNCE_RELEASE_1:
            if (pressed) {
                // Дребезг контактов при отпускании
                release_tick = now;
            } else if ((now - release_tick) >= pdMS_TO_TICKS(BTN_DEBOUNCE_MS)) {
                state = BTN_STATE_WAIT_SECOND_PRESS;
            }
            break;

        case BTN_STATE_WAIT_SECOND_PRESS:
            if (pressed) {
                press_start_tick = now;
                state = BTN_STATE_DEBOUNCE_PRESS_2;
            } else if ((now - release_tick) >= pdMS_TO_TICKS(BTN_DOUBLE_CLICK_GAP_MS)) {
                ESP_LOGI(TAG, "Button single click");
                if (single_click_cb != NULL) {
                    single_click_cb();
                }
                state = BTN_STATE_IDLE;
            }
            break;

        case BTN_STATE_DEBOUNCE_PRESS_2:
            if (!pressed) {
                state = BTN_STATE_WAIT_SECOND_PRESS;
            } else if ((now - press_start_tick) >= pdMS_TO_TICKS(BTN_DEBOUNCE_MS)) {
                state = BTN_STATE_PRESSED_2;
            }
            break;

        case BTN_STATE_PRESSED_2:
            if (pressed) {
                if ((now - press_start_tick) >= pdMS_TO_TICKS(BTN_HOLD_MS)) {
                    ESP_LOGI(TAG, "Button hold (3s)");
                    if (hold_cb != NULL) {
                        hold_cb();
                    }
                    release_tick = now;
                    state = BTN_STATE_WAIT_RELEASE;
                }
            } else {
                ESP_LOGI(TAG, "Button double click");
                if (double_click_cb != NULL) {
                    double_click_cb();
                }
                release_tick = now;
                state = BTN_STATE_WAIT_RELEASE;
            }
            break;

        case BTN_STATE_WAIT_RELEASE:
            if (pressed) {
                release_tick = now;
            } else if ((now - release_tick) >= pdMS_TO_TICKS(BTN_DEBOUNCE_MS)) {
                state = BTN_STATE_IDLE;
            }
            break;

        default:
            state = BTN_STATE_IDLE;
            break;
    }
}