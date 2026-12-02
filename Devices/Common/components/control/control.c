#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "button_gestures.h"


#define CONNECTED_BIT BIT0
static EventGroupHandle_t connected_event_group;

#define DELAY 50
#define POLLING_TIME 1500

static const char *TAG = "control";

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
    if (set_callback != NULL) set_callback();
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
    void (*triple_click_cb)(void),
    void (*hold_cb)(void)
)
{
    static button_gestures_t gestures;
    if (condition == NULL) return;
    button_gesture_t event = button_gestures_update(
        &gestures, condition(), (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS));
    if (event == BUTTON_GESTURE_SINGLE && single_click_cb != NULL) single_click_cb();
    if (event == BUTTON_GESTURE_TRIPLE && triple_click_cb != NULL) triple_click_cb();
    if (event == BUTTON_GESTURE_HOLD && hold_cb != NULL) hold_cb();
}
